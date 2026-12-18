#include "OfflineBatches.h"

#include <atomic>
#include <chrono>
#include <fstream>
#include <nlohmann/json.hpp>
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
			std::string path;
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
			uint32_t vertices{}, triangles{};
			std::string_view status;
			bool failed{};
		};

		struct Manager
		{
			std::vector<Batch> batches;
			std::atomic<bool> enabled{}, pending{}, reset{};
			std::atomic<bool> applied{}, settled{};
			std::atomic<uint32_t> active{}, sources{}, failures{};
			bool trace{};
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

		void Verify(const std::string& path, const Json& desc)
		{
			Require(path.size() < 210 && path.ends_with(".nif") && path.find("..") == std::string::npos && path.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_\\-.") == std::string::npos);
			std::ifstream input("Data\\meshes\\" + path, std::ios::binary | std::ios::ate);
			auto length = input.tellg();
			Require(input.good() && length > 0 && length <= 8 * 1024 * 1024 && length == desc.at("size").get<uint32_t>());
			input.seekg(0);
			uint64_t hash = 14695981039346656037ull;
			std::array<char, 16384> buf;
			while (input.read(buf.data(), buf.size()) || input.gcount()) {
				for (std::streamsize i = 0; i < input.gcount(); ++i) hash = (hash ^ static_cast<uint8_t>(buf[i])) * 1099511628211ull;
			}
			Require(input.eof() && hash == desc.at("fnv").get<uint64_t>());
		}

		RE::NiPoint3 Point(const Json& value)
		{
			auto a = value.get<std::array<float, 3>>();
			for (auto x : a) Require(std::isfinite(x));
			return { a[0], a[1], a[2] };
		}

		void Parse(Manager& m, const Json& doc)
		{
			Require(doc.at("version") == 1 && doc.at("groups").is_array() && doc.at("groups").size() <= 512);
			Require(doc.at("models").is_object() && doc.at("models").size() <= 64);
			m.trace = doc.value("diagnostics", false);
			m.enabled = doc.at("enabled").get<bool>();
			std::unordered_set<RE::FormID> owners;
			std::unordered_set<std::string> meshes;
			for (const auto& [key, model] : doc.at("models").items()) {
				Require(key.starts_with("architecture\\whiterun\\wrfarmfence\\wrfencebase"));
				Verify(key, model);
			}
			for (const auto& row : doc.at("groups")) {
				Batch b{};
				b.cell = row.at("cell").get<uint32_t>();
				b.mesh = row.at("mesh").get<std::string>();
				Require(b.cell && b.cell <= 0xffffff && b.mesh.starts_with("csbatches\\csb_") && meshes.insert(b.mesh).second);
				Verify(b.mesh, row);
				b.origin = Point(row.at("origin"));
				Require(row.at("sources").is_array() && row.at("sources").size() >= 2 && row.at("sources").size() <= 32);
				for (const auto& item : row.at("sources")) {
					Source s{};
					s.ref = item.at("ref").get<uint32_t>();
					s.base = item.at("base").get<uint32_t>();
					Require(s.ref && s.base && s.ref <= 0xffffff && s.base <= 0xffffff && owners.insert(s.ref).second);
					s.path = item.at("model").get<std::string>();
					const auto& model = doc.at("models").at(s.path);
					s.vertices = model.at("vertices").get<uint32_t>();
					s.triangles = model.at("triangles").get<uint32_t>();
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

		Shape* Single(RE::NiNode* node, uint32_t vertices, uint32_t triangles)
		{
			if (!node || node->GetChildren().size() != 1 || !node->GetChildren()[0])
				return nullptr;
			auto* shape = node->GetChildren()[0]->AsTriShape();
			if (!shape || shape->collisionObject || shape->GetTrishapeRuntimeData().vertexCount != vertices || shape->GetTrishapeRuntimeData().triangleCount != triangles)
				return nullptr;
			auto& g = shape->GetGeometryRuntimeData();
			if (g.skinInstance || g.alphaProperty || !g.rendererData || !g.shaderProperty || !g.shaderProperty->material)
				return nullptr;
			return shape;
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

		std::string_view Check(Batch& b, bool enable, bool& loaded)
		{
			if (b.failed)
				return "failed";
			if (!enable)
				return "inactive";
			auto* cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(b.cell);
			if (!cell || !cell->IsAttached())
				return "cell";
			RE::NiNode* parent = nullptr;
			std::array<Shape*, 32> shapes{};
			size_t i = 0;
			for (auto& s : b.members) {
				auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(s.ref);
				if (!ref || ref->GetParentCell() != cell || ref->IsDisabled() || ref->IsDeleted())
					return "reference";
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
				auto* shape = Single(root->AsNode(), s.vertices, s.triangles);
				if (!shape || shape->GetAppCulled() != bool(b.replacement) || (s.hidden && s.hidden.get() != shape))
					return "geometry";
				if (!Matches(shape->world, s.transform))
					return "transform";
				shapes[i++] = shape;
			}
			if (b.replacement)
				return b.replacement->parent == parent ? "active" : "detached";
			if (loaded)
				return "queued";
			loaded = true;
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
			auto* combined = Single(node.get(), b.vertices, b.triangles);
			if (!combined || node == model || node->collisionObject || node->parent || node->GetAppCulled() || combined->GetAppCulled()) {
				b.failed = true;
				return "invalid output";
			}
			// A clone need not retain the NIF's names. Give diagnostics a stable identifier.
			const auto name = b.mesh.substr(b.mesh.find_last_of('\\') + 1);
			node->name = name.c_str();
			combined->name = name.c_str();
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
			node->previousWorld = node->world;
			combined->previousWorld = combined->world;
			b.replacement = node;
			for (size_t j = 0; j < i; ++j) {
				b.members[j].hidden.reset(shapes[j]);
				shapes[j]->SetAppCulled(true);
			}
			return "active";
		}

		void Update(Manager& m)
		{
			auto enabled = m.enabled.load() && !m.reset.exchange(false);
			bool loaded = false;
			uint32_t groups = 0, sources = 0, failures = 0;
			bool changed = false;
			for (auto& b : m.batches) {
				auto state = Check(b, enabled, loaded);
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
						logger::info("[OfflineBatches] cell={:08X} {} -> {}", b.cell, b.mesh, state);
					b.status = state;
				}
			}
			m.active = groups;
			m.sources = sources;
			m.failures = failures;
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
		if (GetModuleHandleW(L"SkyrimPrecombines.dll")) {
			logger::warn("[OfflineBatches] Faster Objects present, keeping original scene");
			return;
		}
		try {
			Require(in.tellg() > 0 && in.tellg() < 16 * 1024 * 1024);
			in.seekg(0);
			auto m = std::make_unique<Manager>();
			Parse(*m, Json::parse(in));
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
			auto start = m->trace ? Clock::now() : Clock::time_point{};
			Update(*m);
			if (m->trace)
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
		if (!batch && !name.starts_with("WRFenceBase"))
			return;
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
			{ "originalPasses", originalPasses.load() }, { "batchPasses", batchPasses.load() },
			{ "originalTriangles", originalTriangles.load() }, { "batchTriangles", batchTriangles.load() }
		};
	}

	void Reset()
	{
		if (auto* m = manager.load())
			m->reset.store(true);
	}
}
