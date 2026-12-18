#include "LodBatches.h"
#include <RE/B/BSMultiBoundAABB.h>
#include <RE/B/BSMultiBound.h>

#include <atomic>
#include <bit>
#include <chrono>
#include <fstream>
#include <map>
#include <memory>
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
			Piece original{};
		};

		struct Group
		{
			std::vector<Member> members;
			std::string name;
			uint32_t vertices{}, triangles{};
			bool wide{};
			Piece mesh;
			bool active{}, suppressed{}, ready{};
		};

		struct Metrics
		{
			uint32_t visited{}, blocks{}, matches{}, candidates{}, active{}, sources{}, descChanges{}, missing{}, ambiguous{}, ancestor{}, rejected{}, held{}, badOutput{};
			uint32_t moved{}, wrongBounds{};
			uint64_t triangles{};
		};

		struct Manager
		{
			std::vector<Group> groups;
			bool fullRange{};
			std::map<Key, std::vector<Member*>> lookup;
			RE::NiPointer<Node> library, bundle;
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

		void Read(Manager& m, const Json& doc)
		{
			m.fullRange = doc.at("version") == 2;
			Require((doc.at("version") == 1 || m.fullRange) && doc.at("world") == "Tamriel");
			if (m.fullRange)
				Require(doc.at("visibility") == "all-members-full-per-pass");
			auto& groups = doc.at("groups");
			Require(groups.is_array() && !groups.empty() && groups.size() <= 4096);
			const auto mesh = doc.at("mesh").get<std::string>();
			Require(mesh == "meshes\\csbatches\\lodbatches.nif");
			Verify("Data\\" + mesh, doc);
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
					Require(row.at("segmentPolicy") == "full-range");
					g.wide = row.at("alphaTest").get<bool>() || row.at("shape") != "obj";
				}
				auto& members = row.at("members");
				Require(members.is_array() && members.size() >= 2 && members.size() <= 63);
				for (const auto& member : members) {
					auto block = member.at("chunk").get<std::array<int, 3>>();
					const auto [lod, x, y] = block;
					Require((lod == 8 || lod == 16) && row.at("lod") == lod && x >= -512 && x <= 512 && y >= -512 && y <= 512);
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
					Require((s.name == "obj" || (m.fullRange && s.name == "objSnow")) && s.layer.empty());
					if (m.fullRange) {
						const auto& box = member.at("multibound");
						const auto& seg = member.at("segments");
						Require(seg.size() == 1 && seg.at(0).size() == 2 && seg.at(0).at(0) == 0 && seg.at(0).at(1) == nt &&
						        member.at("desc") == row.at("desc") && row.at("shape").get<std::string>() == s.name && box.at("mode") == 1);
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
					s.key = { lod, x, y, nv, nt };
					g.members.push_back(std::move(s));
				}
				Require(g.vertices <= 65535 && g.triangles <= 65535 && row.at("vertices") == g.vertices && row.at("triangles") == g.triangles);
				m.groups.push_back(std::move(g));
			}
			RE::BSModelDB::DBTraits::ArgsType args{};
			args.unk8 = false;
			args.unkA = false;
			args.postProcess = false;
			Require(RE::BSModelDB::Demand(mesh.c_str(), m.library, args) == RE::BSResource::ErrorCode::kNone);
			Require(m.library && m.library->GetChildren().size() == m.groups.size());
			for (uint16_t i = 0; i < m.groups.size(); ++i) {
				auto& g = m.groups[i];
				auto& obj = m.library->GetChildren()[i];
				auto* shape = obj ? obj->AsTriShape() : nullptr;
				Require(shape && shape->GetTrishapeRuntimeData().vertexCount == g.vertices && shape->GetTrishapeRuntimeData().triangleCount == g.triangles);
				auto& data = shape->GetGeometryRuntimeData();
				Require(data.rendererData && !data.skinInstance && data.shaderProperty && data.shaderProperty->material && !shape->collisionObject);
				for (auto& s : g.members)
					m.lookup[s.key].push_back(&s);
			}
		}

		// Modes 1 and 4 observe the engine's actual append stream for this camera.
		// A detached library never enters vanilla culling. Only complete groups can
		// replace a sequence of fully visible leaves before pass registration.
		struct ViewPlan
		{
			struct Batch { Piece mesh; uint64_t full; };
			struct Entry { uint16_t group; uint64_t bit; };
			RE::NiPointer<Node> root, bundle;
			std::vector<Piece> pinned;
			std::vector<Batch> batches;
			std::unordered_map<const RE::BSGeometry*, Entry> byShape;
			bool replace{};
			bool includeReflections{};
			std::atomic<uint64_t> reflectionViews{}, secondarySaved{};
			std::atomic<uint64_t> visits{}, primary{}, appends{}, complete{}, partial{}, emitted{}, saved{}, overflow{};
			std::atomic<uint64_t> listViews{}, plainViews{}, collected{}, inScope{}, multiBounds{};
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
			struct Call { RE::BSGeometry* shape; int32_t alpha; uint16_t group; };
			struct State { uint64_t seen; int32_t alpha; bool invalid; bool sent; };
			ViewPlan* plan;
			RE::NiCullingProcess* process;
			RE::BSCullingProcess* target;
			uint32_t n;
			uint32_t received;
			uint32_t parents;
			bool passThrough;
			bool secondary;
			State groups[4096];
			Call calls[4096];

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
							target->AppendVirtual(*b.mesh, c.alpha);
							saved += std::popcount(s.seen) - 1;
							++sent;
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
				v->Flush(true);
				return func(process, geometry, alpha);
			}
			const auto [group, bit] = it->second;
			auto& s = v->groups[group];
			if (!s.seen)
				s.alpha = alpha;
			s.invalid |= s.alpha != alpha || (s.seen & bit) != 0;
			s.seen |= bit;
			v->target = process;
			v->calls[v->n++] = { &geometry, alpha, group };
			if (!v->plan->replace)
				func(process, geometry, alpha);
		}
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
				if (list)
					++plan->listViews;
				else if (plain)
					++plan->plainViews;
				auto* cull = list || plain ? static_cast<RE::BSCullingProcess*>(process) : nullptr;
				const auto before = cull ? cull->objectArray.size() : 0u;
				static thread_local View view;
				view.plan = plan.get();
				view.process = process;
				view.n = 0;
				view.received = 0;
				view.parents = 0;
				view.passThrough = false;
				view.secondary = !main;
				std::fill_n(view.groups, plan->batches.size(), View::State{});
				currentView = &view;
				func(node, process, alpha);
				currentView = nullptr;
				if (view.n)
					view.Flush(false);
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
			plan->replace = mode >= 4;
			plan->includeReflections = mode == 5;
			for (auto& g : m.groups) {
				if (!g.ready || (plan->replace && !g.active))
					continue;
				auto group = static_cast<uint16_t>(plan->batches.size());
				uint64_t bit = 1;
				for (auto& s : g.members) {
					plan->pinned.push_back(s.original);
					Require(plan->byShape.emplace(s.original.get(), ViewPlan::Entry{ group, bit }).second);
					bit <<= 1;
				}
				plan->batches.push_back({ g.mesh, bit - 1 });
			}
			visibility.store(plan);
			trackedRoot.store(m.parent.get());
		}

		void Clear(Manager& m)
		{
			trackedRoot.store(nullptr);
			visibility.store(nullptr);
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
				}
				g.active = g.suppressed = g.ready = false;
				g.mesh.reset();
			}
			m.bundle.reset();
			m.parent.reset();
			m.roots.clear();
			m.stats = {};
			m.applied = 0;
		}

		bool OwnedPath(Shape* shape, Node* root)
		{
			auto* p = shape->parent;
			for (int n = 0; p && n < 6; n++, p = p->parent) {
				if (p == root)
					return true;
				if (p->GetAppCulled())
					break;
			}
			return false;
		}

		void Visit(Manager& m, Node* n, int depth, std::unordered_set<const Member*>& duplicates)
		{
			if (depth > 5 || n->GetAppCulled())
				return;
			for (const auto& obj : n->GetChildren()) {
				if (!obj || obj->GetAppCulled())
					continue;
				if (auto* sub = obj->AsNode()) {
					Visit(m, sub, depth + 1, duplicates);
					continue;
				}
				auto* sh = obj->AsTriShape();
				if (!sh)
					continue;
				++m.stats.visited;
				if ((sh->world.scale != 8.f && sh->world.scale != 16.f) || !n->name.empty() || sh->GetUserData())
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

		bool MakeMesh(Manager& m, Group& group, uint16_t index)
		{
			auto* source = m.library->GetChildren()[index]->AsTriShape();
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
			if (!Compatible(group.members[0].original.get(), mesh)) {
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

		void Rebuild(Manager& m, Node* root, int mode)
		{
			auto begin = Clock::now();
			Clear(m);
			m.parent.reset(root);
			auto& stat = m.stats;
			std::unordered_set<const Member*> duplicates;
			for (auto& obj : root->GetChildren()) {
				auto* node = obj ? obj->AsNode() : nullptr;
				if (!node)
					continue;
				m.roots.emplace_back(node);
				++stat.blocks;
				Visit(m, node, 0, duplicates);
			}
			std::map<Shape*, unsigned> reuse;
			for (auto& g : m.groups)
				for (auto& s : g.members)
					if (s.original)
						++reuse[s.original.get()];
			if (mode > 1) {
				m.bundle.reset(Node::Create(static_cast<uint16_t>(m.groups.size())));
				Require(static_cast<bool>(m.bundle));
				m.bundle->name = "CSLOD_Batches";
				m.bundle->local = mode >= 4 ? RE::NiTransform{} : root->world.Invert();
			}
			for (uint16_t i = 0; i < m.groups.size(); ++i) {
				auto& g = m.groups[i];
				if (std::ranges::any_of(g.members, [](const auto& s) { return !s.original; })) {
					++stat.missing;
					continue;
				}
				if (std::ranges::any_of(g.members, [&](const auto& s) { return duplicates.contains(&s) || reuse[s.original.get()] != 1; })) {
					++stat.ambiguous;
					continue;
				}
				if (std::ranges::any_of(g.members, [&](const auto& s) { return !OwnedPath(s.original.get(), root); })) {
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
				if (!MakeMesh(m, g, i))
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
					++stat.active;
					stat.sources += static_cast<uint32_t>(g.members.size());
					stat.triangles += g.triangles;
				}
				if (mode < 4)
					root->UpdateUpwardPass(update);
			}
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
			for (auto& g : m.groups) {
				if (!g.active)
					continue;
				if (!g.mesh || g.mesh->parent != m.bundle.get() || g.mesh->GetAppCulled())
					return true;
				for (auto& s : g.members)
					if (s.original->GetAppCulled() != g.suppressed || !OwnedPath(s.original.get(),root))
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
			stl::write_vfunc<0x34, OnVisible<Node>>(RE::VTABLE_NiNode[0]);
			stl::write_vfunc<0x34, OnVisible<RE::BSMultiBoundNode>>(RE::VTABLE_BSMultiBoundNode[0]);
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
			if (mode < 0 || mode > 5)
				return { { "error", "Expected 0..5" } };
			m->reset.store(false);
			m->mode.store(mode);
			Tick(*m);
		}
		const auto& s = m->stats;
		auto v = visibility.load();
		return {
			{ "root", m->parent && m->parent->GetRTTI() ? m->parent->GetRTTI()->GetName() : "" },
			{ "reflectionViews", v ? v->reflectionViews.load() : 0 }, { "secondarySaved", v ? v->secondarySaved.load() : 0 },
			{ "listViews", v ? v->listViews.load() : 0 }, { "plainViews", v ? v->plainViews.load() : 0 },
			{ "collected", v ? v->collected.load() : 0 }, { "inScope", v ? v->inScope.load() : 0 },
			{ "multiBounds", v ? v->multiBounds.load() : 0 },
			{ "visits", v ? v->visits.load() : 0 }, { "primary", v ? v->primary.load() : 0 },
			{ "appends", v ? v->appends.load() : 0 }, { "complete", v ? v->complete.load() : 0 },
			{ "partial", v ? v->partial.load() : 0 }, { "emitted", v ? v->emitted.load() : 0 },
			{ "saved", v ? v->saved.load() : 0 }, { "overflow", v ? v->overflow.load() : 0 },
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
