#include "OfflineBatches.h"
#include "WaterTiles.h"
#include <map>
#include <mutex>

#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <span>
#include <nlohmann/json.hpp>
#include <set>
#include <unordered_set>

namespace OfflineBatches
{
	namespace
	{
		using Json = nlohmann::json;
		using Shape = RE::BSTriShape;
		constexpr auto manifest = R"(Data\SKSE\Plugins\CommunityShaders\OfflineBatches.json)";

		struct Source
		{
			RE::FormID ref, base;
			std::string path, leaf;
			RE::NiTransform transform;
			uint32_t vertices, triangles;
			RE::NiPointer<Shape> hidden;
		};

		struct Batch
		{
			RE::FormID cell;
			std::string mesh;
			std::vector<Source> members;
			RE::NiPoint3 origin;
			RE::NiPointer<RE::NiNode> replacement;
			uint32_t vertices{}, triangles{}, retryFrames{};
			std::string_view status;
			std::string_view detail;
			RE::FormID inspected{};
			uint32_t runtimeFlags{};
			float fade{};
			bool failed{};
			uint64_t lastVisit{}, fileHash{};
			uint32_t fileBytes{};
		};

		struct Manager
		{
			std::vector<Batch> batches;
			std::map<RE::FormID, std::set<std::string, std::less<>>> tracedLeaves;
			bool namedLeaves{};
			std::atomic<bool> enabled{}, pending{}, reset{};
			std::atomic<bool> applied{}, settled{};
			std::atomic<uint32_t> active{}, sources{}, failures{};
			std::atomic<uint32_t> sourceRejects{}, lightRejects{}, coolingDown{}, queuedGroups{};
			std::atomic<uint64_t> modelAttempts{}, outputRejects{};
			size_t nextLoad{};
			bool trace{};
			bool byCell{};
			std::unordered_map<RE::FormID, std::vector<size_t>> byForm;
			std::vector<size_t> visible, pendingList;
			uint64_t visit{};
			std::atomic<uint32_t> candidates{}, cells{};
			std::atomic<uint64_t> updates{}, visits{}, restored{}, verified{};
		};

		// No Ni objects are accessed by DevBench or released during DLL teardown.
		std::atomic<Manager*> manager{};
		std::atomic<uint64_t> frames{}, originalPasses{}, batchPasses{}, originalTriangles{}, batchTriangles{};
		std::atomic<uint64_t> updateNs{};

		void Require(bool condition)
		{
			if (!condition)
				throw std::runtime_error("invalid or stale offline batch manifest");
		}

		bool SamePath(std::string_view path, std::string_view other)
		{
			return std::ranges::equal(path, other, [](char c, char expected) {
				if (c == '/')
					c = '\\';
				if (c >= 'A' && c <= 'Z')
					c = static_cast<char>(c - 'A' + 'a');
				return c == expected;
			});
		}

		void ValidatePath(const std::string& path)
		{
			Require(path.size() < 210 && path.ends_with(".nif") && path.find("..") == std::string::npos && path.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_\\-.") == std::string::npos);
		}

		void Verify(const std::string& path, uint32_t size, uint64_t expected)
		{
			ValidatePath(path);
			std::ifstream input("Data\\meshes\\" + path, std::ios::binary | std::ios::ate);
			auto length = input.tellg();
			Require(input.good() && length > 0 && length <= 8 * 1024 * 1024 && length == size);
			input.seekg(0);
			uint64_t hash = 14695981039346656037ull;
			std::array<char, 16384> buf;
			while (input.read(buf.data(), buf.size()) || input.gcount()) {
				for (std::streamsize i = 0; i < input.gcount(); ++i) hash = (hash ^ static_cast<uint8_t>(buf[i])) * 1099511628211ull;
			}
			Require(input.eof() && hash == expected);
		}

		void Verify(const std::string& path, const Json& desc)
		{
			Verify(path, desc.at("size").get<uint32_t>(), desc.at("fnv").get<uint64_t>());
		}

		RE::FormID ResolveForm(const Json& item, const char* number, const char* key, bool qualified)
		{
			const auto id = item.at(number).get<RE::FormID>();
			Require(id && id < 0xff000000);
			if (qualified) {
				const auto& form = item.at(key).get_ref<const std::string&>();
				Require(form.size() > 7 && form[6] == ':' && form.find('\0') == std::string::npos);
				const std::string_view plugin(form.data() + 7, form.size() - 7);
				RE::FormID local{};
				const auto end = form.data() + 6;
				const auto parsed = std::from_chars(form.data(), end, local, 16);
				Require(parsed.ec == std::errc{} && parsed.ptr == end && local && (id < 0xfe000000 || local <= 0xfff));
				auto* mods = RE::TESDataHandler::GetSingleton();
				if (!mods || mods->LookupFormID(local, plugin) != id)
					throw std::runtime_error("changed load order for " + form);
			} else {
				Require(id <= 0xffffff);
			}
			return id;
		}

		RE::NiPoint3 Point(const Json& value)
		{
			auto a = value.get<std::array<float, 3>>();
			for (auto x : a) Require(std::isfinite(x));
			return { a[0], a[1], a[2] };
		}

		void Parse(Manager& m, const Json& doc)
		{
			const auto version = doc.at("version").get<uint32_t>();
			m.byCell = version == 3;
			Require((version == 1 || version == 2 || m.byCell) && doc.at("groups").is_array() && doc.at("groups").size() <= (m.byCell ? 16384u : 512u));
			Require(doc.at("models").is_object() && doc.at("models").size() <= (m.byCell ? 1024u : 64u));
			if (m.byCell)
				Require(doc.at("world") == "Tamriel" && doc.at("mode") == "resident-cell" && !doc.at("enabled").get<bool>());
			m.trace = doc.value("diagnostics", false);
			m.namedLeaves = version >= 2;
			m.enabled = doc.at("enabled").get<bool>();
			std::set<std::pair<RE::FormID, std::string>> owners;
			std::unordered_set<std::string> meshes;
			for (const auto& [key, model] : doc.at("models").items()) {
				Require(m.namedLeaves || key.starts_with("architecture\\whiterun\\wrfarmfence\\wrfencebase"));
				Verify(key, model);
			}
			for (const auto& row : doc.at("groups")) {
				Batch b{};
				b.cell = ResolveForm(row, "cell", "cellKey", m.byCell);
				b.mesh = row.at("mesh").get<std::string>();
				Require(b.mesh.starts_with("csbatches\\csb_") && meshes.insert(b.mesh).second);
				if (m.byCell) {
					ValidatePath(b.mesh);
					b.fileHash = row.at("fnv").get<uint64_t>();
					b.fileBytes = row.at("size").get<uint32_t>();
					Require(b.fileBytes && b.fileBytes <= 8 * 1024 * 1024);
					m.byForm[b.cell].push_back(m.batches.size());
				} else {
					Verify(b.mesh, row);
					m.visible.push_back(m.batches.size());
				}
				b.origin = Point(row.at("origin"));
				Require(row.at("sources").is_array() && row.at("sources").size() >= 2 && row.at("sources").size() <= 32);
				for (const auto& item : row.at("sources")) {
					Source s{};
					s.ref = ResolveForm(item, "ref", "refKey", m.byCell);
					s.base = ResolveForm(item, "base", "baseKey", m.byCell);
					if (m.namedLeaves) {
						s.leaf = item.at("leaf").get<std::string>();
						Require(!s.leaf.empty() && s.leaf.size() < 120 &&
							s.leaf.find('\0') == std::string::npos);
					}
					Require(owners.emplace(s.ref, s.leaf).second);
					if (m.trace && m.namedLeaves)
						m.tracedLeaves[s.ref].insert(s.leaf);
					s.path = item.at("model").get<std::string>();
					const auto& model = doc.at("models").at(s.path);
					const auto& geometry = m.namedLeaves ? item : model;
					s.vertices = geometry.at("vertices").get<uint32_t>();
					s.triangles = geometry.at("triangles").get<uint32_t>();
					Require(s.vertices && s.triangles && s.vertices <= 65535 && s.triangles <= 65535);
					b.vertices += s.vertices;
					b.triangles += s.triangles;
					s.transform.translate = Point(item.at("position"));
					s.transform.scale = item.at("scale").get<float>();
					Require(s.transform.scale > 0 && s.transform.scale < 100);
					const auto r = item.at("rotation").get<std::array<float, 9>>();
					for (int j = 0; j < 9; ++j) {
						Require(std::isfinite(r[j]));
						s.transform.rotate.entry[j / 3][j % 3] = r[j];
					}
					b.members.emplace_back(std::move(s));
				}
				Require(b.vertices <= 65535 && b.triangles <= 65535);
				m.batches.emplace_back(std::move(b));
			}
			m.visible.reserve(m.batches.size());
			m.pendingList.reserve(m.batches.size());
		}

		bool Matches(const RE::NiTransform& a, const RE::NiTransform& b)
		{
			if ((a.translate - b.translate).Length() > 0.05f || std::abs(a.scale - b.scale) > 0.0001f)
				return false;
			for (int i = 0; i < 3; i++)
				for (int j = 0; j < 3; j++)
					if (std::abs(a.rotate.entry[i][j] - b.rotate.entry[i][j]) > 0.0001f)
						return false;
			return true;
		}

		Shape* FindLeaf(RE::NiNode* node, uint32_t vertices, uint32_t triangles, std::string_view leaf = {})
		{
			if (!node || (leaf.empty() && node->GetChildren().size() != 1))
				return nullptr;
			Shape* shape = nullptr;
			for (auto& child : node->GetChildren()) {
				if (!child || (!leaf.empty() && std::string_view(child->name) != leaf))
					continue;
				if (shape || !child->AsTriShape())
					return nullptr;
				shape = child->AsTriShape();
			}
			if (!shape || shape->collisionObject || shape->GetTrishapeRuntimeData().vertexCount != vertices || shape->GetTrishapeRuntimeData().triangleCount != triangles)
				return nullptr;
			auto& g = shape->GetGeometryRuntimeData();
			if (g.skinInstance || g.alphaProperty || !g.rendererData || !g.shaderProperty || !g.shaderProperty->material)
				return nullptr;
			return shape;
		}

		bool CompatibleLeaf(Shape& source, Shape& output, Batch& batch)
		{
			auto* a = netimmerse_cast<RE::BSLightingShaderProperty*>(source.GetGeometryRuntimeData().shaderProperty.get());
			auto* b = netimmerse_cast<RE::BSLightingShaderProperty*>(output.GetGeometryRuntimeData().shaderProperty.get());
			using enum RE::BSShaderProperty::EShaderPropertyFlag;
			using NiFlag = RE::NiAVObject::Flag;
			const auto shadowFlags = static_cast<uint32_t>(NiFlag::kShadowCaster) | static_cast<uint32_t>(NiFlag::kShadowReceiver);
			const auto reject = [&batch](std::string_view reason) {
				batch.detail = reason;
				return false;
			};
			if (!a || !b || !a->material || !b->material)
				return reject("no lighting material");
			if (a->alpha != b->alpha || std::bit_cast<uint64_t>(source.GetGeometryRuntimeData().vertexDesc) !=
				std::bit_cast<uint64_t>(output.GetGeometryRuntimeData().vertexDesc))
				return reject("alpha or vertex layout");
			if (a->flags.underlying() != b->flags.underlying())
				return reject("shader flags");
			if (a->flags.any(kProjectedUV, kDecal, kDynamicDecal, kTreeAnim, kSnow))
				return reject("unsupported technique");
			if ((source.GetFlags().underlying() ^ output.GetFlags().underlying()) & shadowFlags)
				return reject("shadow flags");
			auto* am = a->material;
			auto* bm = b->material;
			if (am->GetType() != RE::BSShaderMaterial::Type::kLighting || am->GetType() != bm->GetType() ||
				am->GetFeature() != bm->GetFeature() || am->hashKey != bm->hashKey || !am->DoIsCopy(bm))
				return reject("material mismatch");
			const auto* al = a->lightData;
			const auto* bl = b->lightData;
			if (!al || !bl)
				return (!al && !bl) || reject("missing light list");
			if (al->activeLightMask != bl->activeLightMask)
				return reject("light mask");
			return std::ranges::equal(al->lights, bl->lights) || reject("light list");
		}

		void Restore(Batch& b)
		{
			if (!b.replacement)
				return;
			if (auto* parent = b.replacement->parent) {
				parent->DetachChild(b.replacement.get());
				RE::NiUpdateData data{};
				parent->UpdateUpwardPass(data);
			}
			b.replacement.reset();
			for (auto& s : b.members) {
				if (s.hidden)
					s.hidden->SetAppCulled(false);
				s.hidden.reset();
			}
		}

		std::string_view Check(Manager& m, Batch& b, bool enable, bool& loaded)
		{
			b.inspected = b.runtimeFlags = 0;
			b.fade = -1.f;
			if (b.failed)
				return "failed";
			if (!enable) {
				b.retryFrames = 0;
				b.detail = {};
				return "inactive";
			}
			auto* cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(b.cell);
			if (!cell || !cell->IsAttached()) {
				b.retryFrames = 0;
				return "cell";
			}
			RE::NiNode* parent = nullptr;
			std::array<Shape*, 32> shapes{};
			size_t i = 0;
			for (auto& s : b.members) {
				auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(s.ref);
				b.inspected = s.ref;
				b.runtimeFlags = ref ? ref->GetFormFlags() : 0u;
				b.fade = -1.f;
				if (!ref)
					return "missing reference";
				if (ref->GetParentCell() != cell)
					return "moved reference";
				if (ref->IsDisabled() || ref->IsDeleted())
					return "disabled or deleted";
				auto* base = ref->GetBaseObject();
				if (!base || base->GetFormID() != s.base || !base->Is(RE::FormType::Static))
					return "base";
				const char* model = base->As<RE::TESObjectSTAT>()->GetModel();
				if (!model || !SamePath(model, s.path))
					return "model";
				auto* root = ref->Get3D();
				if (!root || !root->parent || root->GetAppCulled())
					return "root";
				if (!parent)
					parent = root->parent;
				if (parent != root->parent)
					return "different parents";
				if (!s.leaf.empty()) {
					using enum RE::ExtraDataType;
					auto& extra = ref->extraList;
					// Zero on disk, 0x9 on initialized Skyrim.esm references in SE.
					// Keep persistent (0x400), altered and conditional objects out.
					constexpr auto metadata = static_cast<uint32_t>(RE::TESForm::RecordFlags::kInitialized) |
					                          static_cast<uint32_t>(RE::TESForm::RecordFlags::kMaster);
					if (b.runtimeFlags & ~metadata)
						return "reference flags";
					if (extra.HasType(kEnableStateParent) || extra.HasType(kLinkedRef) ||
						extra.HasType(kActivateRef) || extra.HasType(kActivateRefChildren))
						return "conditional reference";
					if (auto* fade = root->AsFadeNode()) {
						b.fade = fade->GetRuntimeData().currentFade;
						if (!(b.fade >= 0.999f))
							return "fade";
					}
				}
				auto* shape = FindLeaf(root->AsNode(), s.vertices, s.triangles, s.leaf);
				if (!shape || shape->GetAppCulled() != bool(b.replacement) || (s.hidden && s.hidden.get() != shape))
					return "geometry";
				if (!Matches(shape->world, s.transform))
					return "transform";
				shapes[i++] = shape;
			}
			if (b.replacement) {
				if (b.replacement->parent != parent)
					return "detached";
				if (!b.members.front().leaf.empty()) {
					auto* combined = FindLeaf(b.replacement.get(), b.vertices, b.triangles);
					if (!combined || !std::ranges::all_of(std::span(shapes).first(i), [combined, &b](Shape* shape) {
						return CompatibleLeaf(*shape, *combined, b);
					})) {
						b.retryFrames = 120;
						return "runtime material or lights";
					}
				}
				return "active";
			}
			if (b.retryFrames) {
				--b.retryFrames;
				return "output cooldown";
			}
			// Compare live sources before spending the single model request
			// for this update. A transient mismatch never blocks another group.
			if (!b.members.front().leaf.empty()) {
				for (size_t j = 0; j < i; ++j) {
					if (!CompatibleLeaf(*shapes[j], *shapes[0], b))
						return "source incompatibility";
				}
			}
			if (loaded)
				return "queued";
			loaded = true;
			b.detail = {};
			if (b.fileBytes) {
				try {
					Verify(b.mesh, b.fileBytes, b.fileHash);
				} catch (const std::exception&) {
					b.failed = true;
					logger::warn("[OfflineBatches] changed asset {}", b.mesh);
					return "output verification";
				}
				b.fileBytes = 0;
				++m.verified;
			}
			RE::NiPointer<RE::NiNode> model;
			auto args = RE::BSModelDB::DBTraits::ArgsType{};
			auto path = "meshes\\" + b.mesh;
			if (RE::BSModelDB::Demand(path.c_str(), model, args) != RE::BSResource::ErrorCode::kNone || !model) {
				b.failed = true;
				return "demand failed";
			}
			RE::NiCloningProcess process{};
			process.scale = { 1, 1, 1 };
			RE::NiPointer<RE::NiObject> clone(model->CreateClone(process));
			RE::NiPointer<RE::NiNode> node(clone ? clone->AsNode() : nullptr);
			auto* combined = FindLeaf(node.get(), b.vertices, b.triangles);
			if (!combined || node == model || node->collisionObject || node->parent || node->GetAppCulled() || combined->GetAppCulled()) {
				b.failed = true;
				return "invalid output";
			}
			// A clone need not retain the NIF's names. Give diagnostics a stable identifier.
			const auto name = b.mesh.substr(b.mesh.find_last_of('\\') + 1);
			node->name = name.c_str();
			combined->name = name.c_str();
			if (!b.members.front().leaf.empty()) {
				// Loading may have adjusted the original's shader configuration.
				if (!CompatibleLeaf(*shapes[0], *combined, b)) {
					// A clone owns its own render pass list. Do not copy raw light
					// pointers or reuse the original geometry's property instance.
					auto& original = shapes[0]->GetGeometryRuntimeData().shaderProperty;
					RE::NiCloningProcess shaderProcess{};
					shaderProcess.scale = { 1, 1, 1 };
					RE::NiPointer<RE::NiObject> property(original->CreateClone(shaderProcess));
					if (!property || property.get() == original.get() || property->GetRTTI() != original->GetRTTI()) {
						b.retryFrames = 120;
						return "no independent shader";
					}
					combined->GetGeometryRuntimeData().shaderProperty.reset(static_cast<RE::BSShaderProperty*>(property.get()));
					if (!combined->GetGeometryRuntimeData().shaderProperty->material) {
						b.retryFrames = 120;
						return "missing cloned material";
					}
				}
			}
			auto* material = combined->GetGeometryRuntimeData().shaderProperty->material;
			for (size_t j = 0; j < i; ++j) {
				auto* src = shapes[j]->GetGeometryRuntimeData().shaderProperty->material;
				if (src->GetType() != RE::BSShaderMaterial::Type::kLighting || src->GetType() != material->GetType() ||
					src->GetFeature() != material->GetFeature() || !src->DoIsCopy(material)) {
					b.failed = true;
					return "material";
				}
			}
			RE::NiTransform world{};
			world.translate = b.origin;
			node->local = parent->world.Invert() * world;
			parent->AttachChild(node.get(), true);
			if (node->parent != parent) {
				b.failed = true;
				return "attach failed";
			}
			RE::NiUpdateData update{};
			update.flags.set(RE::NiUpdateData::Flag::kDirty);
			node->Update(update);
			parent->UpdateUpwardPass(update);
			if (!Matches(combined->world, world) || !(combined->worldBound.radius > 0)) {
				parent->DetachChild(node.get());
				parent->UpdateUpwardPass(update);
				b.failed = true;
				return "bound";
			}
			if (!b.members.front().leaf.empty() &&
				!std::ranges::all_of(std::span(shapes).first(i), [combined, &b](Shape* shape) {
					return CompatibleLeaf(*shape, *combined, b);
				})) {
				parent->DetachChild(node.get());
				parent->UpdateUpwardPass(update);
				b.retryFrames = 120;
				return "runtime material or lights";
			}
			node->previousWorld = node->world;
			combined->previousWorld = combined->world;
			b.replacement = node;
			for (size_t j = 0; j < i; ++j) {
				b.members[j].hidden.reset(shapes[j]);
				shapes[j]->SetAppCulled(true);
			}
			return "active";
		}

		void SelectCells(Manager& m, bool enabled)
		{
			// A grid can fill in over multiple frames after travel. Read its
			// attached cells directly, without searching through the world.
			auto* tes = RE::TES::GetSingleton();
			auto* grid = enabled && tes && !tes->interiorCell ? tes->gridCells : nullptr;
			uint32_t attached = 0;
			++m.visit;
			m.pendingList.clear();
			if (grid && grid->cells && grid->length <= 31) {
				for (uint32_t x = 0; x < grid->length; ++x) {
					for (uint32_t y = 0; y < grid->length; ++y) {
						auto* cell = grid->GetCell(x, y);
						if (!cell || !cell->IsAttached())
							continue;
						const auto it = m.byForm.find(cell->GetFormID());
						if (it == m.byForm.end())
							continue;
						for (const auto i : it->second) {
							auto& batch = m.batches[i];
							if (batch.lastVisit == m.visit)
								continue;
							batch.lastVisit = m.visit;
							m.pendingList.push_back(i);
						}
						++attached;
					}
				}
			}
			for (const auto i : m.visible) {
				auto& batch = m.batches[i];
				if (batch.lastVisit == m.visit)
					continue;
				if (batch.replacement)
					++m.restored;
				Restore(batch);
				batch.status = "inactive";
				batch.retryFrames = 0;
			}
			m.visible.swap(m.pendingList);
			m.cells = attached;
		}

		void Update(Manager& m)
		{
			auto enabled = m.enabled.load() && !m.reset.exchange(false);
			if (m.byCell)
				SelectCells(m, enabled);
			m.candidates = static_cast<uint32_t>(m.visible.size());
			++m.updates;
			m.visits += m.visible.size();
			bool loaded = false;
			uint32_t groups = 0, sources = 0, failures = 0;
			bool changed = false;
			uint32_t sourceRejects = 0, lightRejects = 0, cooling = 0, queued = 0;
			const size_t start = m.nextLoad;
			for (size_t offset = 0; offset < m.visible.size(); ++offset) {
				const auto index = (start + offset) % m.visible.size();
				auto& b = m.batches[m.visible[index]];
				const bool hadLoad = loaded;
				auto state = Check(m, b, enabled, loaded);
				if (loaded && !hadLoad) {
					m.nextLoad = (index + 1) % m.visible.size();
					++m.modelAttempts;
					if (state != "active")
						++m.outputRejects;
				}
				if (state == "source incompatibility") {
					++sourceRejects;
					lightRejects += b.detail == "light list" || b.detail == "light mask" || b.detail == "missing light list";
				}
				cooling += state == "output cooldown";
				queued += state == "queued";
				if (state != "active")
					Restore(b);
				else {
					++groups;
					sources += static_cast<uint32_t>(b.members.size());
				}
				failures += b.failed;
				if (state != b.status) {
					changed = true;
					if (m.trace && state != "queued")
						logger::info("[OfflineBatches] cell={:08X} {} -> {} ref={:08X} flags={:08X} fade={:.4f} {}",
							b.cell, b.mesh, state, b.inspected, b.runtimeFlags, b.fade,
							b.retryFrames || state == "source incompatibility" ? b.detail : std::string_view{});
					b.status = state;
				}
			}
			m.active = groups;
			m.sources = sources;
			m.failures = failures;
			m.sourceRejects = sourceRejects;
			m.lightRejects = lightRejects;
			m.coolingDown = cooling;
			m.queuedGroups = queued;
			if (!enabled)
				m.nextLoad = 0;
			m.applied = enabled;
			const bool wasSettled = m.settled.exchange(!loaded);
			if (loaded ? m.trace : changed || !wasSettled)
				logger::info("[OfflineBatches] active={} sources={} enabled={}", groups, sources, enabled);
		}
	}

	void DataLoaded()
	{
		if (REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97)
			return;
		std::ifstream in(manifest, std::ios::binary | std::ios::ate);
		if (!in)
			return;
		try {
			Require(in.tellg() > 0 && in.tellg() < 16 * 1024 * 1024);
			in.seekg(0);
			auto m = std::make_unique<Manager>();
			const auto doc = Json::parse(in);
			if (GetModuleHandleW(L"SkyrimPrecombines.dll")) {
				// This diagnostic lane leaves FO Hi-Z available. FO must not own
				// precombined leaves while this manager changes app-cull flags.
				const auto ini = std::filesystem::absolute(L"Data\\SKSE\\Plugins\\SkyrimPrecombines.ini");
				constexpr auto missing = UINT{ 2 };
				if (doc.at("version") != 2 || !doc.value("allowFasterObjectsHiZ", false) ||
					GetPrivateProfileIntW(L"General", L"bEnabled", missing, ini.c_str()) != 0 ||
					GetPrivateProfileIntW(L"General", L"bRuntimeBake", missing, ini.c_str()) != 0 ||
					GetPrivateProfileIntW(L"Developer", L"bDeveloperShortcuts", missing, ini.c_str()) != 0) {
					logger::warn("[OfflineBatches] Faster Objects precombine ownership is unverified");
					return;
				}
			}
			Parse(*m, doc);
			if (m->batches.empty())
				return;
			diagnostics.store(m->trace);
			logger::info("[OfflineBatches] Community Shaders validated {} groups", m->batches.size());
			manager.store(m.release());
		} catch (const std::exception& e) {
			logger::warn("[OfflineBatches] keeping originals: {}", e.what());
		}
	}

	void QueueUpdate()
	{
		auto* m = manager.load();
		if (!m)
			return;
		if (m->trace)
			frames.fetch_add(1, std::memory_order_relaxed);
		if ((!m->enabled && !m->applied && m->settled) || m->pending.exchange(true))
			return;
		SKSE::GetTaskInterface()->AddTask([m] {
			using Clock = std::chrono::steady_clock;
			auto start = (m->trace || m->byCell) ? Clock::now() : Clock::time_point{};
			Update(*m);
			if (m->trace || m->byCell)
				updateNs.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count(), std::memory_order_relaxed);
			m->pending.store(false);
		});
	}

	void CountLightingPass(RE::BSGeometry* geometry)
	{
		if (!geometry)
			return;
		const std::string_view name = geometry->name;
		const bool batch = name.starts_with("csb_");
		if (!batch) {
			auto* m = manager.load();
			if (m && m->namedLeaves) {
				const auto* ref = geometry->GetUserData();
				if (!ref)
					return;
				const auto it = m->tracedLeaves.find(ref->GetFormID());
				if (it == m->tracedLeaves.end() || !it->second.contains(name))
					return;
			} else if (!name.starts_with("WRFenceBase")) {
				return;
			}
		}
		if (auto* shape = geometry->AsTriShape()) {
			(batch ? batchPasses : originalPasses).fetch_add(1, std::memory_order_relaxed);
			(batch ? batchTriangles : originalTriangles).fetch_add(shape->GetTrishapeRuntimeData().triangleCount, std::memory_order_relaxed);
		}
	}

	Json Control(const Json& args)
	{
		auto* m = manager.load();
		if (!m)
			return Json{ { "available", false } };
		const auto action = args.value("action", "status");
		if (action == "enable" || action == "disable") {
			m->enabled.store(action == "enable");
		} else if (action != "status") {
			return Json{ { "error", "expected status, enable or disable" } };
		}
		return Json{
			{ "available", true }, { "requested", m->enabled.load() }, { "enabled", m->applied.load() },
			{ "settled", m->settled.load() && m->applied.load() == m->enabled.load() },
			{ "groups", m->batches.size() }, { "active", m->active.load() }, { "sources", m->sources.load() },
			{ "failures", m->failures.load() }, { "diagnostics", m->trace }, { "frames", frames.load() },
			{ "updateNs", updateNs.load() },
			{ "byCell", m->byCell }, { "cells", m->cells.load() }, { "candidates", m->candidates.load() },
			{ "updates", m->updates.load() }, { "visits", m->visits.load() }, { "restored", m->restored.load() },
			{ "verified", m->verified.load() },
			{ "sourceRejects", m->sourceRejects.load() }, { "lightRejects", m->lightRejects.load() },
			{ "outputCooldown", m->coolingDown.load() }, { "queuedGroups", m->queuedGroups.load() },
			{ "modelAttempts", m->modelAttempts.load() }, { "outputRejects", m->outputRejects.load() },
			{ "originalPasses", originalPasses.load() }, { "batchPasses", batchPasses.load() },
			{ "originalTriangles", originalTriangles.load() }, { "batchTriangles", batchTriangles.load() }
		};
	}

	namespace
	{
		using Tile = std::array<int, 3>;
		using GroupKey = std::array<int, 3>;
		struct WaterGroup
		{
			RE::FormID form;
			float z;
			int x, y;
			uint32_t mesh;
		};

		struct WaterSet
		{
			RE::NiPointer<Shape> batch;
			std::vector<RE::NiPointer<Shape>> originals;
			size_t sources{};

			void Apply(bool enabled)
			{
				batch->SetAppCulled(!enabled);
				for (auto& obj : originals)
					obj->SetAppCulled(enabled);
			}
		};

		struct TileLibrary
		{
			RE::NiPointer<RE::NiNode> root;
			std::vector<std::vector<Tile>> patterns;
			std::map<GroupKey, std::vector<WaterGroup>> plan;
			std::mutex mutex;
			bool enabled = true;
			bool comparison{};
			uint32_t unmatched{}, failed{}, visited{}, planned{};
			std::map<RE::BSMultiBoundNode*, std::vector<WaterSet>> live;
		};
		std::atomic<TileLibrary*> tiles{};
	}

	void LoadWaterTiles()
	{
		if (REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97 || tiles.load())
			return;
		std::ifstream in(R"(Data\SKSE\Plugins\CommunityShaders\WaterTiles.json)", std::ios::binary | std::ios::ate);
		if (!in)
			return;
		try {
			Require(in.tellg() > 0 && in.tellg() < 8 * 1024 * 1024);
			in.seekg(0);
			const auto doc = Json::parse(in);
			Require(doc.at("version") == 2 && doc.at("world") == "Tamriel");
			Verify("water\\watermesh.nif", doc.at("source"));
			Verify("csbatches\\watertiles.nif", doc);
			auto lib = std::make_unique<TileLibrary>();
			lib->comparison = doc.at("comparison").get<bool>();
			lib->patterns = doc.at("patterns").get<std::vector<std::vector<Tile>>>();
			Require(!lib->patterns.empty() && lib->patterns.size() <= 4096);
			const auto& groups = doc.at("groups");
			Require(groups.is_array() && !groups.empty() && groups.size() <= 65536);
			lib->planned = static_cast<uint32_t>(groups.size());
			for (const auto& row : groups) {
				const auto key = row.at("chunk").get<GroupKey>();
				const auto origin = row.at("origin").get<std::array<int, 2>>();
				const auto index = row.at("index").get<uint32_t>();
				const auto form = row.at("form").get<uint32_t>();
				const auto height = row.at("z").get<float>();
				const auto level = key[0];
				Require(level == 8 || level == 16 || level == 32);
				Require(index < lib->patterns.size() && form && std::abs(height) < 50000);
				for (size_t j = 0; j < 2; ++j) {
					Require(key[j + 1] >= -32768 && key[j + 1] <= 32768);
					Require(origin[j] >= key[j + 1] && origin[j] < key[j + 1] + level);
				}
				lib->plan[key].push_back({ form, height, origin[0], origin[1], index });
			}

			RE::BSModelDB::DBTraits::ArgsType args{};
			args.unk8 = false;
			args.unkA = false;
			args.postProcess = false;
			Require(RE::BSModelDB::Demand("meshes\\csbatches\\watertiles.nif", lib->root, args) == RE::BSResource::ErrorCode::kNone);
			Require(lib->root && lib->root->GetChildren().size() == lib->patterns.size());
			for (size_t i = 0; i < lib->patterns.size(); ++i) {
				const auto& pattern = lib->patterns[i];
				Require(pattern.size() >= 2 && pattern.size() <= 1024);
				for (auto& t : pattern)
					Require(t[0] >= -32 && t[0] <= 32 && t[1] >= -32 && t[1] <= 32 && t[2] > 0 && t[2] <= 32);
				auto& child = lib->root->GetChildren()[static_cast<uint16_t>(i)];
				auto* shape = child ? child->AsTriShape() : nullptr;
				Require(shape && shape->GetTrishapeRuntimeData().triangleCount == 2 * pattern.size() &&
						shape->GetTrishapeRuntimeData().vertexCount == 4 * pattern.size() &&
						shape->GetGeometryRuntimeData().rendererData && shape->GetGeometryRuntimeData().shaderProperty);
			}
			logger::info("[WaterTiles] {} layouts, {} planned groups, comparison={}", lib->patterns.size(), groups.size(), lib->comparison);
			tiles.store(lib.release());
		} catch (const std::exception& e) {
			logger::warn("[WaterTiles] keeping standard water: {}", e.what());
		}
	}

	bool CompareWaterTiles()
	{
		const auto* lib = tiles.load();
		return lib && lib->comparison;
	}

	void AppendWaterTiles(RE::BSMultiBoundNode* water, RE::TESWorldSpace* world, int level, int x, int y, std::vector<WaterRow>& built)
	{
		auto* lib = tiles.load();
		if (!lib || !world || world->GetFormID() != 0x3c || level <= 4)
			return;
		const auto plan = lib->plan.find({ level, x, y });
		if (plan == lib->plan.end())
			return;
		std::scoped_lock lock(lib->mutex);
		if (lib->live.contains(water))
			return;
		// Match actual resolved UW data, never just the chunk or the cell count.
		lib->visited += static_cast<uint32_t>(plan->second.size());
		std::map<Tile, size_t> remaining;
		for (size_t i = 0; i < built.size(); ++i) {
			const auto& row = built[i];
			auto* t = row.second;
			if (!t || !t->form.ptr || (lib->comparison && (!row.first || row.first->GetAppCulled())) ||
				!remaining.emplace(Tile{ t->x, t->y, static_cast<int>(t->size) }, i).second) {
				lib->unmatched += static_cast<uint32_t>(plan->second.size());
				return;
			}
		}

		std::vector<size_t> matched;
		for (const auto& group : plan->second) {
			WaterSet set;
			matched.clear();
			const auto& pattern = lib->patterns[group.mesh];
			const WaterCache::Instruction* representative = nullptr;
			for (const auto& t : pattern) {
				const auto it = remaining.find({ group.x + t[0], group.y + t[1], t[2] });
				if (it == remaining.end())
					break;
				auto [shape, record] = built[it->second];
				if (record->form.ptr->GetFormID() != group.form || record->waterHeight != group.z)
					break;
				representative = record;
				if (lib->comparison)
					set.originals.emplace_back(shape);
				matched.push_back(it->second);
				remaining.erase(it);
			}
			if (matched.size() != pattern.size()) {
				++lib->unmatched;
				continue;
			}

			auto* source = lib->root->GetChildren()[static_cast<uint16_t>(group.mesh)]->AsTriShape();
			RE::NiCloningProcess process{};
			process.scale = { 1, 1, 1 };
			RE::NiPointer<RE::NiObject> clone(source->CreateClone(process));
			auto* shape = clone ? clone->AsTriShape() : nullptr;
			if (!shape || shape == source || shape->parent || !shape->GetGeometryRuntimeData().shaderProperty) {
				++lib->failed;
				continue;
			}
			shape->local.scale = 1.0f;
			shape->local.translate = { (group.x - x) * 4096.0f + 2048.0f, (group.y - y) * 4096.0f + 2048.0f, group.z };
			shape->name = "CSWaterTileGroup";
			water->AttachChild(shape, true);
			if (shape->parent != water) {
				++lib->failed;
				continue;
			}
			// Retire input rows only after a complete match and a successful attach.
			// Remaining rows are processed by UW's standard path.
			if (!lib->comparison) {
				for (auto i : matched)
					built[i].second = nullptr;
			}
			set.sources = matched.size();
			built.emplace_back(shape, representative);
			set.batch.reset(shape);
			set.Apply(lib->enabled);
			lib->live[water].emplace_back(std::move(set));
		}
		if (!lib->comparison)
			std::erase_if(built, [](const auto& row) { return !row.second; });
	}

	void ForgetWaterTiles(RE::BSMultiBoundNode* water)
	{
		if (auto* lib = tiles.load()) {
			std::scoped_lock lock(lib->mutex);
			lib->live.erase(water);
		}
	}

	Json WaterControl(const Json& args)
	{
		auto* lib = tiles.load();
		if (!lib)
			return { { "available", false } };
		std::scoped_lock lock(lib->mutex);
		const auto action = args.value("action", "status");
		if (action != "status" && action != "enable" && action != "disable")
			return { { "error", "expected status, enable or disable" } };
		if (action != "status" && !lib->comparison)
			return { { "error", "Rebuild with --comparison to keep the original water tiles" } };
		if (action != "status")
			lib->enabled = action == "enable";
		size_t groups = 0, sources = 0, mixed = 0;
		for (auto& [parent, sets] : lib->live) {
			for (auto& set : sets) {
				if (action != "status")
					set.Apply(lib->enabled);
				++groups;
				sources += set.sources;
				if (set.batch->GetAppCulled() == lib->enabled ||
					std::ranges::any_of(set.originals, [lib](const auto& obj) { return obj->GetAppCulled() != lib->enabled; }))
					++mixed;
			}
		}
		return { { "available", true }, { "enabled", lib->enabled }, { "chunks", lib->live.size() },
			{ "groups", groups }, { "tiles", sources }, { "mixed", mixed }, { "comparison", lib->comparison },
			{ "planned", lib->planned }, { "visited", lib->visited }, { "unmatched", lib->unmatched },
			{ "failed", lib->failed }, { "rejected", lib->unmatched + lib->failed } };
	}

	void Reset()
	{
		if (auto* m = manager.load())
			m->reset.store(true);
	}
}
