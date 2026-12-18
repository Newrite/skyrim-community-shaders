#include "LodBatches.h"
#include "LabIndirect.h"
#include "LodSegments.h"
#include <RE/B/BSMultiBoundAABB.h>
#include <RE/B/BSMultiBound.h>
#include <RE/B/BSSubIndexTriShape.h>

#include <atomic>
#include <bit>
#include <chrono>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <nlohmann/json.hpp>

namespace LodBatches
{
	namespace
	{
		using Json = nlohmann::json;
		using Shape = RE::BSTriShape;
		using Node = RE::NiNode;
		using Piece = RE::NiPointer<Shape>;
		using Key = std::array<int, 5>;
		using Clock = std::chrono::steady_clock;
		constexpr auto manifest = R"(Data\SKSE\Plugins\CommunityShaders\LodBatches.json)";

		struct Member
		{
			Key key;
			RE::NiPoint3 center;
			float radius{};
			uint64_t desc{};
			std::string name, layer;
			RE::NiPoint3 boxCenter{}, extent{};
			uint32_t parentIndex{};
			bool bounded{};
			LodSegments::Layout segments{};
			LabIndirect::ResidentMember bounds;
			Piece original{};
			Node* originalParent{};
		};

		struct Group
		{
			std::vector<Member> members;
			std::vector<LabIndirect::ResidentMember> ranges;
			std::string name;
			uint32_t vertices{}, triangles{};
			bool wide{}, liveMask{}, alphaTest{};
			uint16_t page{};
			Piece mesh;
			bool active{}, suppressed{}, ready{};
		};

		struct Page
		{
			std::string path;
			uint32_t first{}, count{}, bytes{};
			RE::NiPointer<Node> model;
			bool used{};
		};

		struct Metrics
		{
			uint32_t visited{}, blocks{}, matches{}, candidates{}, active{}, sources{}, descChanges{}, missing{}, ambiguous{}, ancestor{}, rejected{}, held{}, badOutput{};
			uint32_t moved{}, wrongBounds{};
			uint32_t bindings{}, blended{}, shader{}, transform{};
			uint64_t triangles{};
		};

		struct Manager
		{
			std::vector<Group> groups;
			bool fullRange{};
			std::map<Key, std::vector<Member*>> lookup;
			std::vector<Page> pages;
			bool paged{};
			bool native{};
			RE::NiPointer<Node> bundle;
			std::vector<uint16_t> activeGroups;
			std::vector<RE::NiPointer<Node>> roots;
			RE::NiPointer<Node> parent;
			std::atomic<int> mode{ 0 };
			std::atomic<bool> pending{}, reset{};
			int applied{};
			uint64_t updates{}, rebuilds{}, updateNs{}, rebuildNs{}, lastNs{};
			std::string reason{ "disabled" };
			Metrics stats{};
		};

		// DevBench marshals control to the game thread. The render thread only posts tasks.
		std::atomic<Manager*> manager{};

		void Require(bool value)
		{
			if (!value)
				throw std::runtime_error("invalid LOD batch or mismatched input");
		}

		void Verify(const std::string& path, const Json& spec)
		{
			std::ifstream f(path, std::ios::binary | std::ios::ate);
			Require(f && f.tellg() > 0 && f.tellg() <= 256 * 1024 * 1024 && f.tellg() == spec.at("size").get<uint32_t>());
			f.seekg(0);
			std::array<char, 32768> buf;
			uint64_t hash = 14695981039346656037ull;
			while (f.read(buf.data(), buf.size()) || f.gcount())
				for (std::streamsize j = 0; j < f.gcount(); ++j)
					hash = (hash ^ static_cast<uint8_t>(buf[j])) * 1099511628211ull;
			Require(f.eof() && hash == spec.at("fnv").get<uint64_t>());
		}

		void ReadNative(Manager& m, const Json& doc)
		{
			Require(doc.at("world") == "Tamriel" && doc.at("visibility") == "native-index-ranges");
			const auto& groups = doc.at("groups");
			Require(groups.is_array() && !groups.empty() && groups.size() < 65535);
			m.native = true;
			m.groups.reserve(groups.size());
			std::set<std::string> files;
			std::set<std::pair<std::string, uint32_t>> owners;
			for (const auto& row : groups) {
				const auto [lod, x, y] = row.at("chunk").get<std::array<int, 3>>();
				Require((lod == 4 || lod == 8 || lod == 16) && x >= -512 && x <= 512 && y >= -512 && y <= 512);
				const auto path = std::format("Tamriel.{}.{}.{}.bto", lod, x, y);
				if (files.insert(path).second)
					Verify("Data\\meshes\\terrain\\tamriel\\objects\\" + path, doc.at("sources").at(path));
				auto& g = m.groups.emplace_back();
				g.vertices = row.at("vertices").get<uint32_t>();
				g.triangles = row.at("triangles").get<uint32_t>();
				Require(g.vertices > 0 && g.vertices <= 65535 && g.triangles > 1 && g.triangles <= 65535);
				auto& s = g.members.emplace_back();
				s.name = row.at("shape").get<std::string>();
				Require(s.name == "obj" || s.name == "objSnow" || s.name == "objSnowHD");
				s.parentIndex = row.at("index").get<uint32_t>();
				Require(owners.emplace(path, s.parentIndex).second);
				s.desc = row.at("desc").get<uint64_t>();
				s.key = { lod, x, y, int(g.vertices), int(g.triangles) };
				auto c = row.at("center").get<std::array<float, 3>>();
				s.center = { c[0], c[1], c[2] };
				s.radius = row.at("radius").get<float>();
				auto box = row.at("box").get<std::array<float, 6>>();
				s.boxCenter = { box[0], box[1], box[2] };
				s.extent = { box[3], box[4], box[5] };
				s.bounded = true;
				Require(std::isfinite(s.center.Length()) && s.radius > 0 && s.radius < 500000 &&
				        std::isfinite(s.boxCenter.Length()) && std::isfinite(s.extent.Length()));
				const auto& ranges = row.at("ranges");
				Require(ranges.is_array() && ranges.size() >= 2 && ranges.size() <= 63);
				uint32_t cursor = 0;
				for (const auto& item : ranges) {
					const auto a = item.get<std::array<int, 7>>();
					Require(a[0] > 0 && a[0] % 3 == 0 && uint32_t(a[0]) <= 3 * g.triangles - cursor);
					auto& part = g.ranges.emplace_back();
					part.first = cursor;
					part.count = static_cast<uint32_t>(a[0]);
					cursor += part.count;
					for (int k = 0; k < 3; ++k) {
						part.low[k] = static_cast<float>(a[1+k]);
						part.high[k] = static_cast<float>(a[4+k]);
						Require(part.low[k] <= part.high[k] && part.low[k] >= c[k] - s.radius - 2.f &&
						        part.high[k] <= c[k] + s.radius + 2.f);
					}
				}
				Require(cursor == 3 * g.triangles);
				m.lookup[s.key].push_back(&s);
			}
		}

		void Read(Manager& m, const Json& doc)
		{
			if (doc.at("version") == 4)
				return ReadNative(m, doc);
			m.paged = doc.at("version") == 3;
			m.fullRange = doc.at("version") == 2 || m.paged;
			Require((doc.at("version") == 1 || m.fullRange) && doc.at("world") == "Tamriel");
			if (m.fullRange)
				Require(doc.at("visibility") == "all-members-full-per-pass");
			auto& groups = doc.at("groups");
			Require(groups.is_array() && !groups.empty() && groups.size() <= 4096);
			if (m.paged) {
				const auto& pages = doc.at("pages");
				Require(pages.is_array() && !pages.empty() && pages.size() <= 32);
				uint32_t next = 0;
				for (const auto& page : pages) {
					const auto path = std::format("meshes\\csbatches\\worldlod{}.nif", m.pages.size());
					const auto count = page.at("count").get<uint32_t>();
					Require(page.at("mesh") == path && page.at("first") == next &&
					        count > 0 && count <= 768 && next + count <= groups.size());
					Verify("Data\\" + path, page);
					m.pages.push_back({ path, next, count, page.at("size").get<uint32_t>() });
					next += count;
				}
				Require(next == groups.size());
			} else {
				const auto mesh = doc.at("mesh").get<std::string>();
				Require(mesh == "meshes\\csbatches\\lodbatches.nif");
				Verify("Data\\" + mesh, doc);
				m.pages.push_back({ mesh, 0, static_cast<uint32_t>(groups.size()), doc.at("size").get<uint32_t>() });
			}
			std::set<std::string> files;
			std::set<std::pair<std::string, int>> used;
			m.groups.reserve(groups.size());
			for (auto& row : groups) {
				Group g{};
				Require(row.at("index") == m.groups.size());
				g.name = row.at("name").get<std::string>();
				Require(g.name.starts_with("cslod_") && g.name.size() < 64);
				g.wide = row.value("wide", false);
				if (m.fullRange) {
					const auto& policy = row.at("segmentPolicy");
					Require(policy == "full-range" || policy == "live-mask");
					g.liveMask = policy == "live-mask";
					g.alphaTest = row.at("alphaTest").get<bool>();
					Require(row.at("category") == "other");
					g.wide = g.alphaTest || row.at("shape") != "obj";
				}
				auto& members = row.at("members");
				Require(members.is_array() && members.size() >= 2 && members.size() <= 63);
				bool needsMask = false;
				for (const auto& member : members) {
					auto block = member.at("chunk").get<std::array<int, 3>>();
					const auto [lod, x, y] = block;
					Require((lod == 8 || lod == 16 || (m.fullRange && lod == 4) || (m.paged && lod == 32)) &&
					        row.at("lod") == lod && x >= -512 && x <= 512 && y >= -512 && y <= 512);
					const auto path = std::format("Tamriel.{}.{}.{}.bto", lod, x, y);
					Require(member.at("file") == path && used.emplace(path, member.at("parentIndex").get<int>()).second);
					if (files.insert(path).second)
						Verify("Data\\meshes\\terrain\\tamriel\\objects\\" + path, doc.at("sources").at(path));
					int nv = member.at("vertices").get<int>(), nt = member.at("triangles").get<int>();
					Require(nv > 0 && nt > 0 && nv <= 65535 && nt <= 65535);
					g.vertices += nv;
					g.triangles += nt;
					Member s{};
					s.name = member.at("shape").get<std::string>();
					s.layer = member.at("parent").get<std::string>();
					s.parentIndex = member.at("parentIndex").get<uint32_t>();
					Require((s.name == "obj" || (m.fullRange && (s.name == "objSnow" || (lod == 4 && s.name == "objSnowHD")))) && s.layer.empty());
					if (m.fullRange) {
						const auto& box = member.at("multibound");
						const auto& seg = member.at("segments");
						Require(seg.is_array() && !seg.empty() && seg.size() <= LodSegments::maxSegments &&
						        member.at("desc") == row.at("desc") && row.at("shape").get<std::string>() == s.name && box.at("mode") == 1);
						s.segments.count = static_cast<uint32_t>(seg.size());
						s.segments.triangles = static_cast<uint32_t>(nt);
						for (uint32_t i = 0; i < s.segments.count; ++i) {
							Require(seg.at(i).is_array() && seg.at(i).size() == 2);
							const auto [first, count] = seg.at(i).get<std::array<uint32_t, 2>>();
							Require(first <= 3u * s.segments.triangles);
							s.segments.ranges[i] = { first, count };
						}
						Require(s.segments.Valid());
						needsMask |= lod == 4 || s.segments.count != 1;
						const auto c = box.at("center").get<std::array<float, 3>>();
						const auto e = box.at("extent").get<std::array<float, 3>>();
						s.boxCenter = { c[0], c[1], c[2] };
						s.extent = { e[0], e[1], e[2] };
						Require(std::isfinite(s.boxCenter.Length()) && std::isfinite(s.extent.Length()) &&
						        std::ranges::all_of(e, [](float d) { return d >= 0.f && d < 500000.f; }));
						s.bounded = true;
					}
					auto c = member.at("center").get<std::array<float, 3>>();
					s.center = { c[0], c[1], c[2] };
					s.radius = member.at("radius").get<float>();
					s.desc = member.at("desc").get<uint64_t>();
					Require(std::isfinite(s.center.Length()) && s.radius > 0 && s.radius < 500000);
					if (m.paged) {
						const auto& box = member.at("vertexBox");
						s.bounds.low = box.at("min").get<std::array<float, 3>>();
						s.bounds.high = box.at("max").get<std::array<float, 3>>();
						s.bounds.first = box.at("first").get<uint32_t>();
						s.bounds.count = box.at("count").get<uint32_t>();
						Require(s.bounds.count == 3u * nt && s.bounds.first + s.bounds.count == 3u * g.triangles);
						for (int axis = 0; axis < 3; ++axis) {
							const auto lo = s.bounds.low[axis], hi = s.bounds.high[axis];
							Require(std::isfinite(lo) && std::isfinite(hi) && lo <= hi &&
							        lo >= c[axis] - s.radius - 1.f && hi <= c[axis] + s.radius + 1.f);
						}
					}
					s.key = { lod, x, y, nv, nt };
					g.members.push_back(std::move(s));
				}
				Require(g.liveMask == needsMask && g.vertices <= 65535 && g.triangles <= 65535 &&
				        row.at("vertices") == g.vertices && row.at("triangles") == g.triangles);
				m.groups.push_back(std::move(g));
			}
			for (uint16_t i = 0; i < m.pages.size(); ++i) {
				const auto& page = m.pages[i];
				for (uint32_t j = page.first; j < page.first + page.count; ++j) {
					auto& group = m.groups[j];
					group.page = i;
					if (m.paged)
						Require(group.name == std::format("cslod_{}", j));
					for (auto& s : group.members)
						m.lookup[s.key].push_back(&s);
				}
			}
		}

		// A page is demanded only when its first full, compatible group is resident.
		// The catalog alone owns no renderer buffers while the experiment is off.
		void LoadPage(Manager& m, Page& page)
		{
			RE::BSModelDB::DBTraits::ArgsType args{};
			args.unk8 = false;
			args.unkA = false;
			args.postProcess = false;
			RE::NiPointer<Node> model;
			Require(RE::BSModelDB::Demand(page.path.c_str(), model, args) == RE::BSResource::ErrorCode::kNone);
			Require(model && model->GetChildren().size() == page.count);
			for (uint16_t i = 0; i < page.count; ++i) {
				auto& g = m.groups[page.first + i];
				auto& obj = model->GetChildren()[i];
				auto* shape = obj ? obj->AsTriShape() : nullptr;
				Require(shape && shape->GetTrishapeRuntimeData().vertexCount == g.vertices && shape->GetTrishapeRuntimeData().triangleCount == g.triangles);
				auto& data = shape->GetGeometryRuntimeData();
				Require(data.rendererData && !data.skinInstance && data.shaderProperty && data.shaderProperty->material && !shape->collisionObject);
			}
			page.model = std::move(model);
		}

		// Modes 1 and 4 observe the engine's actual append stream for this camera.
		// A detached library never enters vanilla culling. Only complete groups can
		// replace a sequence of fully visible leaves before pass registration.
		bool OwnedPath(Shape* shape, Node* root, bool requireVisible = true);
		enum class LightingMatch : uint8_t
		{
			Ready, OutputMissing, Material, Fade, Transform, Alpha, Property, Effects, Shader, Parameters, LightList, AdditionalLights,
			Blend, MissingAlphaTest, FadeNode, Snow, Count
		};
		constexpr std::array lightingKeys{
			"ready", "outputMissing", "material", "fade", "transform", "alpha", "property", "effectsOrFadeNode",
			"shaderFlagsOrAlpha", "parameters", "lightList", "additionalLights",
			"blended", "missingAlphaTest", "differentFadeNode", "multiIndexSnow"
		};
		static_assert(lightingKeys.size() == static_cast<size_t>(LightingMatch::Count));
		LightingMatch CheckLighting(Shape* original, Shape* baked, bool alphaTest);

		// Skyrim can attach a runtime alpha-test property to an opaque BTO.
		// Keep the native pass and its exact threshold. Blending needs draw order.
		bool SameNonBlendedAlpha(const Shape& source, const Shape& packet)
		{
			const auto* a = source.GetGeometryRuntimeData().alphaProperty.get();
			const auto* b = packet.GetGeometryRuntimeData().alphaProperty.get();
			return (!a && !b) || (a && b && !a->GetAlphaBlending() &&
				a->alphaFlags == b->alphaFlags && a->alphaThreshold == b->alphaThreshold);
		}

		LodSegments::Snapshot ReadSegments(RE::BSGeometry& geometry, const LodSegments::Layout& layout)
		{
			const auto* shape = geometry.AsSubIndexTriShape();
			if (!shape)
				return {};
			const auto& data = shape->GetSubIndexedTrishapeRuntimeData();
			const auto* segments = data.segmentData;
			const auto count = data.numSegments;
			const auto nonSegmented = data.nonSegmented;
			const auto dirtyAtStart = data.unk170;
			if (!segments || count != layout.count || count > LodSegments::maxSegments)
				return {};
			std::array<LodSegments::Record, LodSegments::maxSegments> records;
			for (uint32_t i = 0; i < count; ++i) {
				const auto& s = segments[i];
				records[i] = { s.index, s.unkTriCount, s.numTris, s.unkFlags, s.flags };
			}
			if (data.segmentData != segments || data.numSegments != count || data.nonSegmented != nonSegmented)
				return {};
			return LodSegments::Read(layout, { records.data(), count }, dirtyAtStart || data.unk170, nonSegmented);
		}

		struct ViewPlan
		{
			struct Batch
			{
				Piece mesh;
				uint64_t full;
				uint32_t firstInput;
				uint16_t packetSlot;
				bool liveMask, alphaTest;
			};
			struct Entry { uint16_t group; uint32_t input; uint64_t bit; };
			struct Input { Piece shape; RE::NiPointer<Node> parent; LodSegments::Layout segments; RE::NiTransform transform; };
			RE::NiPointer<Node> root, bundle;
			std::vector<Input> inputs;
			std::vector<Batch> batches;
			std::unordered_map<const RE::BSGeometry*, Entry> byShape;
			int mode{};
			bool replace{};
			bool includeReflections{};
			std::mutex commitMutex;
			bool valid{ true };
			std::atomic<uint64_t> reflectionViews{}, secondarySaved{};
			std::atomic<uint64_t> visits{}, primary{}, appends{}, complete{}, partial{}, emitted{}, saved{}, overflow{};
			std::atomic<uint64_t> listViews{}, plainViews{}, collected{}, inScope{}, multiBounds{};
			std::array<std::atomic<uint64_t>, static_cast<size_t>(LodSegments::Result::Count)> segmentResults{};
			std::array<std::atomic<uint64_t>, lightingKeys.size()> lighting{};
			std::atomic<uint64_t> segmentViews{}, segmentGroups{}, segmentIncomplete{}, segmentAlpha{}, segmentOrder{};
			std::atomic<uint64_t> segmentChanged{}, segmentDetached{}, segmentState{}, segmentUnsupported{}, segmentMask{};

			[[nodiscard]] bool UsesSegments() const noexcept { return mode >= 6; }

			void CountSegment(const Batch& batch, const LodSegments::Snapshot& snapshot)
			{
				++segmentResults[static_cast<size_t>(snapshot.result)];
				segmentMask.store(snapshot.required | (uint64_t(snapshot.requested) << 16) |
					(uint64_t(snapshot.emitted) << 32) | (uint64_t(batch.packetSlot) << 48) |
					(uint64_t(snapshot.result) << 60) | (1ull << 63), std::memory_order_relaxed);
			}
		};
		std::atomic<std::shared_ptr<ViewPlan>> visibility{};
		std::atomic<Node*> trackedRoot{};
		template <bool List>
		struct Append
		{
			static void thunk(RE::BSCullingProcess*, RE::BSGeometry&, int32_t);
			inline static REL::Relocation<decltype(thunk)> func;
		};
		struct View
		{
			struct Call
			{
				RE::BSGeometry* shape;
				int32_t alpha;
				uint16_t group;
				uint32_t input{}, ordinal{};
				LodSegments::Snapshot segments{};
			};
			struct State { uint64_t seen, listed; int32_t alpha; bool invalid; bool sent; };
			ViewPlan* plan;
			RE::NiCullingProcess* process;
			RE::BSCullingProcess* target;
			uint64_t epoch;
			uint32_t n;
			uint32_t received;
			uint32_t parents;
			bool passThrough;
			bool secondary;
			State groups[4096];
			Call calls[4096];

			void FinishSegmentView(RE::BSGeometryListCullingProcess& list, uint32_t begin)
			{
				std::scoped_lock lock(plan->commitMutex);
				if (!plan->valid || passThrough || trackedRoot.load(std::memory_order_relaxed) != plan->root.get())
					return;
				auto& array = list.objectArray;
				const auto end = array.size();
				if (end < begin || list.isGroupingAlphas) {
					++plan->segmentUnsupported;
					return;
				}
				for (uint32_t i = 0; i < end; ++i) {
					if (auto it = plan->byShape.find(array[i].get() ? array[i]->AsGeometry() : nullptr); it != plan->byShape.end()) {
						const auto& entry = it->second;
						auto& state = groups[entry.group];
						if (i < begin || (state.listed & entry.bit)) {
							state.invalid = true;
							++plan->segmentOrder;
						}
						state.listed |= entry.bit;
					}
				}
				for (uint32_t i = 0; i < n; ++i) {
					const auto& call = calls[i];
					auto& state = groups[call.group];
					const auto& batch = plan->batches[call.group];
					const auto& input = plan->inputs[call.input];
					if (state.invalid || state.seen != batch.full)
						continue;
					if (state.listed != state.seen || call.ordinal < begin || call.ordinal >= end ||
						array[call.ordinal].get() != call.shape) {
						state.invalid = true;
						++plan->segmentOrder;
					} else if (input.shape->parent != input.parent.get() || input.shape->GetAppCulled() ||
						input.shape->world != input.transform ||
						!OwnedPath(input.shape.get(), plan->root.get())) {
						state.invalid = true;
						++plan->segmentDetached;
					} else if (ReadSegments(*call.shape, input.segments) != call.segments) {
						state.invalid = true;
						++plan->segmentChanged;
					} else {
						const auto reason = batch.mesh ? CheckLighting(input.shape.get(), batch.mesh.get(), batch.alphaTest) :
						                                 LightingMatch::OutputMissing;
						plan->lighting[static_cast<size_t>(reason)].fetch_add(1, std::memory_order_relaxed);
						if (reason != LightingMatch::Ready) {
							state.invalid = true;
							++plan->segmentState;
						}
					}
				}

				for (uint32_t i = 0; i < n; ++i) {
					auto& state = groups[calls[i].group];
					if (state.sent)
						continue;
					state.sent = true;
					if (state.seen != plan->batches[calls[i].group].full) {
						state.invalid = true;
						++plan->segmentIncomplete;
					}
					if (state.invalid)
						++plan->partial;
					else
						++plan->segmentGroups;
				}
				plan->appends += n;
				if (plan->mode != 7)
					return;
				uint32_t write = begin;
				for (uint32_t i = begin; i < end; ++i) {
					auto it = plan->byShape.find(array[i].get() ? array[i]->AsGeometry() : nullptr);
					if (it == plan->byShape.end() || groups[it->second.group].invalid ||
						!groups[it->second.group].seen) {
						if (write != i)
							array[write] = std::move(array[i]);
						++write;
						continue;
					}
					auto& state = groups[it->second.group];
					const auto& batch = plan->batches[it->second.group];
					if (state.sent) {
						state.sent = false;
						array[write++] = batch.mesh;
						++plan->emitted;
					}
				}
				while (array.size() > write)
					array.pop_back();
				plan->saved += end - write;
			}

			void Flush(bool fallback)
			{
				uint32_t whole = 0, split = 0, sent = 0, saved = 0;
				for (uint32_t i = 0; i < n; ++i) {
					const auto& c = calls[i];
					auto& s = groups[c.group];
					const auto& b = plan->batches[c.group];
					const bool full = !fallback && !s.invalid && s.seen == b.full;
					const bool first = !s.sent;
					if (first) {
						s.sent = true;
						if (full)
							++whole;
						else
							++split;
					}
					if (!plan->replace)
						continue;
					if (full && b.mesh) {
						if (first) {
							const auto beforeAppend = epoch ? target->objectArray.size() : 0u;
							target->AppendVirtual(*b.mesh, c.alpha);
							saved += std::popcount(s.seen) - 1;
							++sent;
							if (epoch && !fallback && !secondary && (plan->mode == 4 || plan->mode == 5) && c.alpha == -1 &&
								target->objectArray.size() == beforeAppend + 1 && target->objectArray.back().get() == b.mesh.get() &&
								!b.liveMask && !b.alphaTest) {
								const auto count = static_cast<uint32_t>(std::popcount(b.full));
								bool allSegmentsVisible = true;
								for (uint32_t j = 0; j < count && allSegmentsVisible; ++j) {
									const auto& input = plan->inputs[b.firstInput + j];
									allSegmentsVisible = SameNonBlendedAlpha(*input.shape, *b.mesh) &&
										ReadSegments(*input.shape, input.segments).result == LodSegments::Result::Full;
								}
								if (allSegmentsVisible)
									LabIndirect::ConfirmFullPacket(epoch, plan->mode, b.packetSlot, b.mesh.get(), s.seen, b.full,
										3u * b.mesh->GetTrishapeRuntimeData().triangleCount);
							}
						}
					} else {
						target->AppendVirtual(*c.shape, c.alpha);
					}
				}
				plan->appends += n;
				plan->complete += whole;
				plan->partial += split;
				plan->emitted += sent;
				plan->saved += saved;
				if (secondary)
					plan->secondarySaved += saved;
				n = 0;
			}
		};
		thread_local View* currentView = nullptr;
		template <bool List>
		void Append<List>::thunk(RE::BSCullingProcess* process, RE::BSGeometry& geometry, int32_t alpha)
		{
			auto* v = currentView;
			if (!v || v->process != process || v->passThrough)
				return func(process, geometry, alpha);
			++v->received;
			auto it = v->plan->byShape.find(&geometry);
			if (it == v->plan->byShape.end())
				return func(process, geometry, alpha);
			if (v->n == std::size(v->calls)) {
				v->passThrough = true;
				++v->plan->overflow;
				if (!v->plan->UsesSegments())
					v->Flush(true);
				return func(process, geometry, alpha);
			}
			const auto [group, input, bit] = it->second;
			auto& s = v->groups[group];
			if (!s.seen)
				s.alpha = alpha;
			s.invalid |= s.alpha != alpha || (s.seen & bit) != 0;
			s.seen |= bit;
			if (v->plan->UsesSegments()) {
				if constexpr (!List) {
					v->passThrough = true;
					++v->plan->segmentUnsupported;
					return func(process, geometry, alpha);
				}
				const auto ordinal = process->objectArray.size();
				const bool direct = alpha == -1 && !process->isGroupingAlphas;
				func(process, geometry, alpha);
				const auto snapshot = ReadSegments(geometry, v->plan->inputs[input].segments);
				if (!direct) {
					s.invalid = true;
					++v->plan->segmentAlpha;
				} else if (process->objectArray.size() != ordinal + 1 || process->objectArray.back().get() != &geometry) {
					s.invalid = true;
					++v->plan->segmentOrder;
				}
				s.invalid |= snapshot.result != LodSegments::Result::Full;
				v->calls[v->n++] = { &geometry, alpha, group, input, ordinal, snapshot };
				return;
			}
			v->target = process;
			v->calls[v->n++] = { &geometry, alpha, group };
			if (!v->plan->replace)
				func(process, geometry, alpha);
		}

		struct OnSegmentVisible
		{
			static void thunk(RE::BSSubIndexTriShape* shape, RE::NiCullingProcess* process, int32_t alpha)
			{
				// This callback precedes the native no-active-ranges check. It can
				// observe an empty mask even when the shape is never appended.
				if (auto* v = currentView; v && v->process == process && v->plan->UsesSegments()) {
					if (auto it = v->plan->byShape.find(shape); it != v->plan->byShape.end()) {
						const auto& entry = it->second;
						v->plan->CountSegment(v->plan->batches[entry.group],
							ReadSegments(*shape, v->plan->inputs[entry.input].segments));
					}
				}
				func(shape, process, alpha);
			}
			inline static REL::Relocation<decltype(thunk)> func;
		};

		template <class T>
		struct OnVisible
		{
			static void thunk(T* node, RE::NiCullingProcess* process, int32_t alpha)
			{
				if constexpr (std::is_same_v<T, RE::BSMultiBoundNode>) {
					if (auto* v = currentView; v && v->process == process)
						++v->parents;
				}
				if (node != trackedRoot.load(std::memory_order_relaxed) || currentView || !process)
					return func(node, process, alpha);
				auto plan = visibility.load();
				if (!plan || plan->root.get() != node)
					return func(node, process, alpha);
				++plan->visits;
				const bool main = process->camera && process->camera == RE::Main::WorldRootCamera();
				const bool reflection = process->camera && !main && netimmerse_cast<const RE::BSCubeMapCamera*>(process->camera);
				if (reflection)
					++plan->reflectionViews;
				if (!main && (!reflection || !plan->includeReflections))
					return func(node, process, alpha);
				if (main)
					++plan->primary;
				const auto vtable = *reinterpret_cast<const uintptr_t*>(process);
				const bool list = vtable == RE::VTABLE_BSGeometryListCullingProcess[0].address();
				const bool plain = vtable == RE::VTABLE_BSCullingProcess[0].address();
				if (plan->UsesSegments() && (!list || !main)) {
					++plan->segmentUnsupported;
					return func(node, process, alpha);
				}
				if (list)
					++plan->listViews;
				else if (plain)
					++plan->plainViews;
				auto* cull = list || plain ? static_cast<RE::BSCullingProcess*>(process) : nullptr;
				const auto before = cull ? cull->objectArray.size() : 0u;
				static thread_local View view;
				view.plan = plan.get();
				view.process = process;
				view.epoch = main && plan->replace ? LabIndirect::CurrentEpoch() : 0;
				view.n = 0;
				view.received = 0;
				view.parents = 0;
				view.passThrough = false;
				view.secondary = !main;
				std::fill_n(view.groups, plan->batches.size(), View::State{});
				{
					struct Scope { ~Scope() { currentView = nullptr; } } scope;
					currentView = &view;
					func(node, process, alpha);
				}
				if (plan->UsesSegments()) {
					++plan->segmentViews;
					if (view.n)
						view.FinishSegmentView(*static_cast<RE::BSGeometryListCullingProcess*>(cull), before);
				} else if (view.n) {
					view.Flush(false);
				}
				plan->inScope += view.received;
				plan->multiBounds += view.parents;
				if (cull && cull->objectArray.size() > before)
					plan->collected += cull->objectArray.size() - before;
			}
			inline static REL::Relocation<decltype(thunk)> func;
		};

		void Publish(Manager& m, int mode)
		{
			auto plan = std::make_shared<ViewPlan>();
			plan->root = m.parent;
			plan->bundle = m.bundle;
			plan->mode = mode;
			plan->replace = mode == 4 || mode == 5;
			plan->includeReflections = mode == 5;
			std::vector<LabIndirect::ResidentPacket> resident;
			for (uint16_t i = 0; i < m.groups.size(); ++i) {
				auto& g = m.groups[i];
				if (!g.ready || (plan->replace && !g.active))
					continue;
				auto group = static_cast<uint16_t>(plan->batches.size());
				const auto firstInput = static_cast<uint32_t>(plan->inputs.size());
				uint64_t bit = 1;
				for (auto& s : g.members) {
					const auto input = static_cast<uint32_t>(plan->inputs.size());
					auto segments = s.segments;
					if (!segments.count) {
						segments.count = 1;
						segments.triangles = static_cast<uint32_t>(s.key[4]);
						segments.ranges[0] = { 0, segments.triangles };
					}
					plan->inputs.push_back({ s.original, RE::NiPointer<Node>(s.original->parent), segments, s.original->world });
					Require(plan->byShape.emplace(s.original.get(), ViewPlan::Entry{ group, input, bit }).second);
					bit <<= 1;
				}
				plan->batches.push_back({ g.active ? g.mesh : Piece{}, bit - 1, firstInput, i, g.liveMask, g.alphaTest });
				if (m.paged && plan->replace && g.active && !g.liveMask && !g.alphaTest) {
					const auto* data = g.mesh->GetGeometryRuntimeData().rendererData;
					if (data && data->indexBuffer) {
						auto& packet = resident.emplace_back();
						packet.slot = i;
						packet.geometry = g.mesh.get();
						packet.indices = REX::W32::AsReal(data->indexBuffer);
						for (const auto& member : g.members)
							packet.members.push_back(member.bounds);
					}
				}
			}
			if (!resident.empty())
				LabIndirect::PublishResident(std::move(resident));
			visibility.store(plan);
			trackedRoot.store(m.parent.get());
		}

		void Clear(Manager& m, bool rebuilding = false)
		{
			trackedRoot.store(nullptr);
			LabIndirect::InvalidateScene();
			if (auto previous = visibility.exchange(nullptr); previous && previous->UsesSegments()) {
				std::scoped_lock lock(previous->commitMutex);
				previous->valid = false;
			}
			if (m.bundle && m.bundle->parent) {
				auto* p = m.bundle->parent;
				p->DetachChild(m.bundle.get());
				RE::NiUpdateData dirty{};
				p->UpdateUpwardPass(dirty);
			}
			for (auto& g : m.groups) {
				for (auto& s : g.members) {
					if (g.suppressed && s.original)
						s.original->SetAppCulled(false);
					s.original.reset();
					s.originalParent = nullptr;
				}
				g.active = g.suppressed = g.ready = false;
				g.mesh.reset();
			}
			m.bundle.reset();
			m.activeGroups.clear();
			for (auto& page : m.pages) {
				page.used = false;
				if (!rebuilding)
					page.model.reset();
			}
			m.parent.reset();
			m.roots.clear();
			m.stats = {};
			m.applied = 0;
		}

		bool OwnedPath(Shape* shape, Node* root, bool requireVisible)
		{
			auto* p = shape->parent;
			for (int n = 0; p && n < 6; n++, p = p->parent) {
				if (p == root)
					return true;
				if (requireVisible && p->GetAppCulled())
					break;
			}
			return false;
		}

		void Visit(Manager& m, Node* n, int depth, bool segmentMode, std::unordered_set<const Member*>& duplicates)
		{
			if (depth > 5 || (!segmentMode && n->GetAppCulled()))
				return;
			for (const auto& obj : n->GetChildren()) {
				if (!obj || (!segmentMode && obj->GetAppCulled()))
					continue;
				if (auto* sub = obj->AsNode()) {
					Visit(m, sub, depth + 1, segmentMode, duplicates);
					continue;
				}
				auto* sh = obj->AsTriShape();
				if (!sh)
					continue;
				++m.stats.visited;
				if ((sh->world.scale != 8.f && sh->world.scale != 16.f && !(segmentMode && sh->world.scale == 4.f)) ||
					!n->name.empty() || sh->GetUserData())
					continue;
				const auto& t = sh->GetTrishapeRuntimeData();
				const auto& pos = sh->world.translate;
				if (!std::isfinite(pos.Length()) || std::abs(pos.x) > 2097152.f || std::abs(pos.y) > 2097152.f || pos.z != 0.f)
					continue;
				int x = static_cast<int>(pos.x / 4096.f), y = static_cast<int>(pos.y / 4096.f);
				if (pos.x != x * 4096.f || pos.y != y * 4096.f)
					continue;
				auto it = m.lookup.find({ static_cast<int>(sh->world.scale), x, y, static_cast<int>(t.vertexCount), static_cast<int>(t.triangleCount) });
				if (it == m.lookup.end())
					continue;
				for (auto* s : it->second) {
					if (s->name != std::string_view(sh->name) || s->layer != std::string_view(n->name))
						continue;
					if ((sh->worldBound.center - s->center).Length() > .15f || std::abs(sh->worldBound.radius - s->radius) > .15f)
						continue;
					if (s->original) {
						duplicates.insert(s);
						continue;
					}
					auto& data = sh->GetGeometryRuntimeData();
					if (std::bit_cast<uint64_t>(data.vertexDesc) != s->desc) {
						++m.stats.descChanges;
						continue;
					}
					if (s->bounded) {
						auto* multi = n->AsMultiBoundNode();
						auto* bound = multi ? multi->GetRuntimeData().multiBound.get() : nullptr;
						auto* box = bound && bound->data ? netimmerse_cast<RE::BSMultiBoundAABB*>(bound->data.get()) : nullptr;
						if (!box || n->GetChildren().size() != 1 || (box->center - s->boxCenter).Length() > .2f || (box->size - s->extent).Length() > .2f) {
							++m.stats.wrongBounds;
							continue;
						}
						if (!n->parent || s->parentIndex >= n->parent->GetChildren().size() || n->parent->GetChildren()[static_cast<uint16_t>(s->parentIndex)].get() != n)
							++m.stats.moved;
					}
					s->original.reset(sh);
					s->originalParent = n;
					++m.stats.matches;
				}
			}
		}

		bool Compatible(Shape* a, Shape* b)
		{
			auto& x = a->GetGeometryRuntimeData();
			auto& y = b->GetGeometryRuntimeData();
			if (!x.rendererData || !y.rendererData || x.skinInstance || y.skinInstance || !x.shaderProperty || !y.shaderProperty ||
				std::bit_cast<uint64_t>(x.vertexDesc) != std::bit_cast<uint64_t>(y.vertexDesc))
				return false;
			auto* m = x.shaderProperty->material;
			auto* n = y.shaderProperty->material;
			auto* pa = x.alphaProperty.get();
			auto* pb = y.alphaProperty.get();
			return m && n && (m->GetType() == RE::BSShaderMaterial::Type::kLighting) && m->GetType() == n->GetType() &&
			       m->GetFeature() == n->GetFeature() && x.shaderProperty->flags == y.shaderProperty->flags &&
			       x.shaderProperty->alpha == y.shaderProperty->alpha && (!pa == !pb) &&
			       (!pa || (pa->alphaFlags == pb->alphaFlags && pa->alphaThreshold == pb->alphaThreshold)) &&
			       (m == n || m->DoIsCopy(n));
		}

		bool SameLights(const RE::BSShaderPropertyLightData& a, const RE::BSShaderPropertyLightData& b)
		{
			return a.activeLightMask == b.activeLightMask && std::ranges::equal(a.lights, b.lights);
		}

		LightingMatch CheckLighting(Shape* original, Shape* baked, bool alphaTest)
		{
			if (!Compatible(original, baked))
				return LightingMatch::Material;
			if (original->GetFadeAmount() != 1.0f || baked->GetFadeAmount() != 1.0f)
				return LightingMatch::Fade;
			if (original->previousWorld != original->world || baked->previousWorld != baked->world ||
				original->world.rotate != RE::NiMatrix3{} || baked->world != RE::NiTransform{})
				return LightingMatch::Transform;
			const auto& originalData = original->GetGeometryRuntimeData();
			const auto& bakedData = baked->GetGeometryRuntimeData();
			const auto* alpha = originalData.alphaProperty.get();
			if (alpha && alpha->GetAlphaBlending())
				return LightingMatch::Blend;
			if (alphaTest && (!alpha || !alpha->GetAlphaTesting()))
				return LightingMatch::MissingAlphaTest;
			if (!SameNonBlendedAlpha(*original, *baked))
				return LightingMatch::Alpha;
			const auto* a = netimmerse_cast<RE::BSLightingShaderProperty*>(originalData.shaderProperty.get());
			const auto* b = netimmerse_cast<RE::BSLightingShaderProperty*>(bakedData.shaderProperty.get());
			using enum RE::BSShaderProperty::EShaderPropertyFlag;
			if (!a || !b || a == b)
				return LightingMatch::Property;
			if (a->effectData || b->effectData)
				return LightingMatch::Effects;
			if (a->fadeNode != b->fadeNode)
				return LightingMatch::FadeNode;
			if (a->flags.any(kMultiIndexSnow))
				return LightingMatch::Snow;
			if (a->flags.any(kProjectedUV, kTreeAnim, kEffectLighting, kRefraction, kTempRefraction,
					kDecal, kDynamicDecal, kScreendoorAlphaFade) ||
				!std::isfinite(a->alpha) || a->alpha != 1.0f)
				return LightingMatch::Shader;
			const bool parametersEqual = bool(a->emissiveColor) == bool(b->emissiveColor) &&
				(!a->emissiveColor || *a->emissiveColor == *b->emissiveColor) &&
				a->emissiveMult == b->emissiveMult && a->forcedDarkness == b->forcedDarkness &&
				a->specularLODFade == b->specularLODFade && a->envmapLODFade == b->envmapLODFade &&
				a->projectedUVParams == b->projectedUVParams && a->projectedUVColor == b->projectedUVColor;
			if (!parametersEqual)
				return LightingMatch::Parameters;
			if (!SameLights(a->lightingLightData, b->lightingLightData))
				return LightingMatch::LightList;
			if (bool(a->lightData) != bool(b->lightData) || (a->lightData && !SameLights(*a->lightData, *b->lightData)))
				return LightingMatch::AdditionalLights;
			return LightingMatch::Ready;
		}

		bool MakeMesh(Manager& m, Group& group, uint16_t index, bool independentProperty)
		{
			auto& page = m.pages[group.page];
			if (!page.model)
				LoadPage(m, page);
			page.used = true;
			auto* source = page.model->GetChildren()[static_cast<uint16_t>(index - page.first)]->AsTriShape();
			RE::NiCloningProcess process{};
			process.scale = { 1, 1, 1 };
			RE::NiPointer<RE::NiObject> clone(source->CreateClone(process));
			auto* mesh = clone ? clone->AsTriShape() : nullptr;
			if (!mesh || mesh == source || mesh->parent || mesh->GetAppCulled())
				return false;
			auto& data = mesh->GetGeometryRuntimeData();
			auto& original = group.members[0].original->GetGeometryRuntimeData();
			if (!data.shaderProperty || !data.rendererData || !original.shaderProperty || !original.shaderProperty->material)
				return false;
			if (auto* alpha = original.alphaProperty.get())
				mesh->AttachProperty(alpha);
			if (independentProperty || !Compatible(group.members[0].original.get(), mesh)) {
				// Loading BTOs may adjust shader flags and settings. Clone a live property,
				// never share a render-pass list between two different geometries.
				RE::NiCloningProcess shaderProcess{};
				shaderProcess.scale = { 1, 1, 1 };
				RE::NiPointer<RE::NiObject> property(original.shaderProperty->CreateClone(shaderProcess));
				if (!property || property.get() == original.shaderProperty.get() ||
				    property->GetRTTI() != original.shaderProperty->GetRTTI())
					return false;
				data.shaderProperty.reset(static_cast<RE::BSShaderProperty*>(property.get()));
				if (!Compatible(group.members[0].original.get(), mesh))
					return false;
			}
			mesh->name = group.name.c_str();
			mesh->local = RE::NiTransform{};
			mesh->SetAppCulled(true);
			m.bundle->AttachChild(mesh, true);
			if (mesh->parent != m.bundle.get())
				return false;
			group.mesh.reset(mesh);
			return true;
		}

		void PublishNative(Manager& m, const std::unordered_set<const Member*>& duplicates,
			const std::map<Shape*, unsigned>& reuse)
		{
			std::vector<LabIndirect::ResidentPacket> scene;
			auto& stat = m.stats;
			for (auto& g : m.groups) {
				auto& s = g.members.front();
				auto* shape = s.original.get();
				if (!shape)
					continue;
				if (duplicates.contains(&s) || reuse.at(shape) != 1) {
					++stat.ambiguous;
					continue;
				}
				const auto& data = shape->GetGeometryRuntimeData();
				const auto* render = data.rendererData;
				const auto* property = data.shaderProperty.get();
				auto* chunk = shape->parent ? shape->parent->parent : nullptr;
				const RE::NiMatrix3 identity{};
				// SE supplies an alpha property even for opaque BTOs. No alpha
				// state is moved or copied on this path. Reject actual blending.
				if (!render || !render->vertexBuffer || !render->indexBuffer) {
					++stat.bindings;
					++stat.rejected;
					continue;
				}
				if (data.alphaProperty && data.alphaProperty->GetAlphaBlending()) {
					++stat.blended;
					++stat.rejected;
					continue;
				}
				if (data.skinInstance || !property || !property->material ||
				    property->material->GetType() != RE::BSShaderMaterial::Type::kLighting) {
					++stat.shader;
					++stat.rejected;
					continue;
				}
				if (!chunk || s.parentIndex >= chunk->GetChildren().size() ||
				    chunk->GetChildren()[static_cast<uint16_t>(s.parentIndex)].get() != shape->parent ||
				    !(shape->world.rotate == identity)) {
					++stat.transform;
					++stat.rejected;
					continue;
				}
				if (scene.size() >= 4096) {
					++stat.held;
					continue;
				}
				auto& packet = scene.emplace_back();
				packet.slot = static_cast<uint32_t>(scene.size() - 1);
				packet.geometry = shape;
				packet.indices = REX::W32::AsReal(render->indexBuffer);
				packet.members = g.ranges;
				++stat.candidates;
				++stat.active;
				stat.sources += static_cast<uint32_t>(g.ranges.size());
				stat.triangles += g.triangles;
			}
			if (!scene.empty())
				LabIndirect::PublishResident(std::move(scene), true);
		}

		void Rebuild(Manager& m, Node* root, int mode)
		{
			auto begin = Clock::now();
			Clear(m, true);
			m.parent.reset(root);
			auto& stat = m.stats;
			std::unordered_set<const Member*> duplicates;
			for (auto& obj : root->GetChildren()) {
				auto* node = obj ? obj->AsNode() : nullptr;
				if (!node)
					continue;
				m.roots.emplace_back(node);
				++stat.blocks;
				Visit(m, node, 0, mode >= 6, duplicates);
			}
			std::map<Shape*, unsigned> reuse;
			for (auto& g : m.groups)
				for (auto& s : g.members)
					if (s.original)
						++reuse[s.original.get()];
			if (m.native) {
				PublishNative(m, duplicates, reuse);
				m.applied = mode;
				m.reason = "native";
				++m.rebuilds;
				m.rebuildNs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-begin).count();
				return;
			}
			if (mode > 1) {
				m.bundle.reset(Node::Create(static_cast<uint16_t>(m.groups.size())));
				Require(static_cast<bool>(m.bundle));
				m.bundle->name = "CSLOD_Batches";
				m.bundle->local = mode >= 4 ? RE::NiTransform{} : root->world.Invert();
			}
			for (uint16_t i = 0; i < m.groups.size(); ++i) {
				auto& g = m.groups[i];
				if (mode < 6 && g.liveMask) {
					++stat.held;
					continue;
				}
				if (std::ranges::any_of(g.members, [](const auto& s) { return !s.original; })) {
					++stat.missing;
					continue;
				}
				if (std::ranges::any_of(g.members, [&](const auto& s) { return duplicates.contains(&s) || reuse[s.original.get()] != 1; })) {
					++stat.ambiguous;
					continue;
				}
				if (std::ranges::any_of(g.members, [&](const auto& s) { return !OwnedPath(s.original.get(), root, mode < 6); })) {
					++stat.ancestor;
					continue;
				}
				if (std::ranges::any_of(g.members, [&](const auto& s) { return !Compatible(s.original.get(), g.members.front().original.get()); })) {
					++stat.rejected;
					continue;
				}
				g.ready = true;
				++stat.candidates;
				if (mode == 1 || (mode == 2 && g.wide)) {
					++stat.held;
					continue;
				}
				if (!MakeMesh(m, g, i, mode >= 6))
					++stat.badOutput;
			}
			if (m.bundle && m.bundle->GetChildren().size()) {
				if (mode < 4) {
					root->AttachChild(m.bundle.get(), true);
					Require(m.bundle->parent == root);
				}
				RE::NiUpdateData update{};
				update.flags.set(RE::NiUpdateData::Flag::kDirty);
				m.bundle->Update(update);
				m.bundle->previousWorld = m.bundle->world;
				for (auto& g : m.groups) {
					if (!g.mesh)
						continue;
					auto* mesh = g.mesh.get();
					if (mesh->parent != m.bundle.get() || mesh->world.scale != 1.0f ||
						mesh->world.translate.Length() > .1f || !(mesh->worldBound.radius > 0) || !std::isfinite(mesh->worldBound.radius)) {
						++stat.badOutput;
						continue;
					}
					mesh->previousWorld = mesh->world;
					// All replacements are connected before any source is hidden.
					mesh->SetAppCulled(false);
					if (mode < 4) {
						for (auto& s : g.members)
							s.original->SetAppCulled(true);
						g.suppressed = true;
					}
					g.active = true;
					m.activeGroups.push_back(static_cast<uint16_t>(&g - m.groups.data()));
					++stat.active;
					stat.sources += static_cast<uint32_t>(g.members.size());
					stat.triangles += g.triangles;
				}
				if (mode < 4)
					root->UpdateUpwardPass(update);
			}
			for (auto& page : m.pages)
				if (!page.used)
					page.model.reset();
			if (mode == 1 || mode >= 4)
				Publish(m, mode);
			m.applied = mode;
			m.reason = "ready";
			++m.rebuilds;
			m.rebuildNs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-begin).count();
			logger::info("[LodBatches] mode={} blocks={} visited={} matched={} eligible={} active={} sources={} failed={} material={} missing={} ambiguous={}",
				mode,stat.blocks,stat.visited,stat.matches,stat.candidates,stat.active,stat.sources,stat.badOutput,stat.rejected,stat.missing,stat.ambiguous);
		}

		bool Changed(Manager& m, Node* root)
		{
			if (root != m.parent.get() || (m.bundle && m.applied < 4 && m.bundle->GetChildren().size() && m.bundle->parent != root))
				return true;
			size_t i = 0;
			for (auto& obj : root->GetChildren()) {
				if (!obj || obj.get() == m.bundle.get())
					continue;
				auto* node = obj->AsNode();
				if (node && (i >= m.roots.size() || m.roots[i++].get() != node))
					return true;
			}
			if (i != m.roots.size())
				return true;
			for (const auto slot : m.activeGroups) {
				const auto& g = m.groups[slot];
				if (!g.mesh || g.mesh->parent != m.bundle.get() || g.mesh->GetAppCulled())
					return true;
				for (auto& s : g.members)
					if (m.applied >= 6 ?
							(s.original->parent != s.originalParent || !OwnedPath(s.original.get(), root, false)) :
							(s.original->GetAppCulled() != g.suppressed || !OwnedPath(s.original.get(), root)))
						return true;
			}
			return false;
		}

		void Tick(Manager& m)
		{
			auto mode = m.mode.load();
			auto* ui = RE::UI::GetSingleton();
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* world = player ? player->GetWorldspace() : nullptr;
			// SE 1.5.97: object root used by DistantObjectBlock::Attach and TLL objects.
			static REL::Relocation<Node**> objects{ REL::ID(516174) };
			Node* root = *objects.get();
			if (!mode || m.reset.exchange(false) || !world || world->GetFormID() != 0x3c || !root ||
				!ui || ui->IsMenuOpen(RE::MapMenu::MENU_NAME) || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) || ui->IsMenuOpen(RE::MainMenu::MENU_NAME)) {
				if (m.applied || m.parent)
					Clear(m);
				m.reason = mode ? "outside" : "disabled";
				return;
			}
			if (m.applied != mode || Changed(m, root)) {
				try {
					Rebuild(m, root, mode);
				} catch (const std::exception& e) {
					Clear(m);
					m.reason = "failed";
					m.mode.store(0);
					logger::error("[LodBatches] original scene restored: {}", e.what());
				}
			}
		}
	}

	void DataLoaded()
	{
		if (REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97)
			return;
		std::ifstream f(manifest, std::ios::binary | std::ios::ate);
		if (!f)
			return;
		try {
			Require(f.tellg() > 0 && f.tellg() <= 16 * 1024 * 1024);
			f.seekg(0);
			auto m = std::make_unique<Manager>();
			Read(*m, Json::parse(f));
			if (m->native) {
				// The engine owns traversal, native object arrays and every segment.
				logger::info("[LodBatches] verified index ranges for {} native shapes", m->groups.size());
				manager.store(m.release());
				return;
			}
			stl::write_vfunc<0x34, OnVisible<Node>>(RE::VTABLE_NiNode[0]);
			stl::write_vfunc<0x34, OnVisible<RE::BSMultiBoundNode>>(RE::VTABLE_BSMultiBoundNode[0]);
			if (m->fullRange)
				stl::write_vfunc<0x34, OnSegmentVisible>(RE::VTABLE_BSSubIndexTriShape[0]);
			stl::write_vfunc<0x18, Append<false>>(RE::VTABLE_BSCullingProcess[0]);
			stl::write_vfunc<0x18, Append<true>>(RE::VTABLE_BSGeometryListCullingProcess[0]);
			logger::info("[LodBatches] validated {} groups, waiting for explicit activation", m->groups.size());
			manager.store(m.release());
		} catch (const std::exception& e) {
			logger::warn("[LodBatches] keeping originals: {}", e.what());
		}
	}

	void Reset()
	{
		if (auto* m = manager.load()) {
			m->mode.store(0);
			m->reset.store(true);
			Clear(*m);
			m->reason = "reset";
		}
	}

	void QueueUpdate()
	{
		auto* m = manager.load();
		if (!m || !m->mode.load() || m->pending.exchange(true))
			return;
		SKSE::GetTaskInterface()->AddTask([m] {
			auto begin = Clock::now();
			Tick(*m);
			m->lastNs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-begin).count();
			m->updateNs += m->lastNs;
			++m->updates;
			m->pending.store(false);
		});
	}

	Json Control(const Json& args)
	{
		auto* m = manager.load();
		if (!m)
			return { { "available", false } };
		auto action = args.value("action", "status");
		if (action != "status") {
			if (action != "set")
				return { { "error", "Expected set or status" } };
			int mode = args.value("mode", -1);
			if (m->native && mode != 0 && mode != 8)
				return { { "error", "Expected 0 or 8 for native BTO metadata" } };
			if (!m->native && (mode < 0 || mode > 7 || (mode >= 6 && !m->fullRange)))
				return { { "error", m->fullRange ? "Expected 0..7" : "Expected 0..5 for this manifest" } };
			m->reset.store(false);
			m->mode.store(mode);
			Tick(*m);
		}
		const auto& s = m->stats;
		auto v = visibility.load();
		const auto segmentMask = v ? v->segmentMask.load(std::memory_order_relaxed) : 0;
		auto lighting = nlohmann::json::object();
		for (size_t i = 0; i < lightingKeys.size(); ++i)
			lighting[lightingKeys[i]] = v ? v->lighting[i].load(std::memory_order_relaxed) : 0;
		auto segmentCount = [&](LodSegments::Result reason) {
			return v ? v->segmentResults[static_cast<size_t>(reason)].load(std::memory_order_relaxed) : 0;
		};
		uint64_t referencedBytes = 0;
		uint32_t loadedPages = 0;
		for (const auto& page : m->pages) {
			if (page.model) {
				referencedBytes += page.bytes;
				++loadedPages;
			}
		}
		return {
			{ "native", m->native }, { "pageCount", m->pages.size() }, { "referencedPages", loadedPages }, { "referencedNifBytes", referencedBytes },
			{ "nativeRejects", { { "buffers", s.bindings }, { "blended", s.blended }, { "shader", s.shader }, { "transformOrOwner", s.transform } } },
			{ "root", m->parent && m->parent->GetRTTI() ? m->parent->GetRTTI()->GetName() : "" },
			{ "reflectionViews", v ? v->reflectionViews.load() : 0 }, { "secondarySaved", v ? v->secondarySaved.load() : 0 },
			{ "listViews", v ? v->listViews.load() : 0 }, { "plainViews", v ? v->plainViews.load() : 0 },
			{ "collected", v ? v->collected.load() : 0 }, { "inScope", v ? v->inScope.load() : 0 },
			{ "multiBounds", v ? v->multiBounds.load() : 0 },
			{ "visits", v ? v->visits.load() : 0 }, { "primary", v ? v->primary.load() : 0 },
			{ "appends", v ? v->appends.load() : 0 }, { "complete", v ? v->complete.load() : 0 },
			{ "partial", v ? v->partial.load() : 0 }, { "emitted", v ? v->emitted.load() : 0 },
			{ "saved", v ? v->saved.load() : 0 }, { "overflow", v ? v->overflow.load() : 0 },
			{ "segments", {
				{ "views", v ? v->segmentViews.load() : 0 }, { "eligibleGroups", v ? v->segmentGroups.load() : 0 },
				{ "lighting", std::move(lighting) },
				{ "missingMember", v ? v->segmentIncomplete.load() : 0 }, { "deferredAlpha", v ? v->segmentAlpha.load() : 0 },
				{ "arrayMismatch", v ? v->segmentOrder.load() : 0 }, { "changed", v ? v->segmentChanged.load() : 0 },
				{ "detachedOrMoved", v ? v->segmentDetached.load() : 0 }, { "materialOrOutput", v ? v->segmentState.load() : 0 },
				{ "unsupportedView", v ? v->segmentUnsupported.load() : 0 },
				{ "full", segmentCount(LodSegments::Result::Full) }, { "partialOrEmpty", segmentCount(LodSegments::Result::Partial) },
				{ "dirty", segmentCount(LodSegments::Result::Dirty) }, { "unavailable", segmentCount(LodSegments::Result::Unavailable) },
				{ "layoutMismatch", segmentCount(LodSegments::Result::LayoutMismatch) }, { "invalidDraw", segmentCount(LodSegments::Result::InvalidDraw) },
				{ "last", { { "observed", bool(segmentMask >> 63) }, { "required", segmentMask & 0xFFFF }, { "requested", (segmentMask >> 16) & 0xFFFF },
					{ "emitted", (segmentMask >> 32) & 0xFFFF }, { "packetSlot", (segmentMask >> 48) & 0xFFF },
					{ "result", (segmentMask >> 60) & 7 } } },
			} },
			{ "available", true }, { "mode", m->applied }, { "requested", m->mode.load() },
			{ "state", m->reason }, { "groups", m->groups.size() }, { "blocks", s.blocks }, { "visited", s.visited },
			{ "matches", s.matches }, { "descChanges", s.descChanges }, { "rejected", s.rejected },
			{ "wrongBounds", s.wrongBounds }, { "reordered", s.moved },
			{ "ambiguous", s.ambiguous }, { "missing", s.missing }, { "ancestor", s.ancestor },
			{ "candidates", s.candidates }, { "active", s.active }, { "sources", s.sources },
			{ "triangles", s.triangles }, { "held", s.held }, { "badOutput", s.badOutput },
			{ "updates", m->updates }, { "rebuilds", m->rebuilds }, { "updateNs", m->updateNs }, { "rebuildNs", m->rebuildNs }, { "lastNs", m->lastNs }
		};
	}
}
