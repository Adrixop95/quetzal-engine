// Unit tests for src/engine/sim/path (plain asserts, no framework). usage: test_path
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "engine/sim/path/courses.hpp"
#include "engine/sim/path/mover.hpp"

using namespace aztec::path;
static int g_fail = 0, g_checks = 0;
#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_fail; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

static u32 rng_state = 12345;
static u32 rnd() { rng_state = rng_state * 1664525u + 1013904223u; return rng_state >> 8; }

static void test_math() {
  for (u64 v : {0ull, 1ull, 2ull, 3ull, 4ull, 15ull, 16ull, 17ull, 1000000ull, 4611686014132420609ull}) { u64 r = isqrt(v); CHECK(r * r <= v && (r + 1) * (r + 1) > v); }
  CHECK(angle_of(1000, 0) == 0); CHECK(angle_of(0, 1000) == 64); CHECK(angle_of(-1000, 0) == 128); CHECK(angle_of(0, -1000) == 192);
  CHECK(angle_of(1000, 1000) == 32); CHECK(angle_of(-1000, -1000) == 160);
  for (int a = 0; a < 256; ++a) { Vec2 v = from_angle(a, 100000); int b = angle_of(v.x, v.y); int d = (b - a + 128 + 256) % 256 - 128; CHECK(d >= -1 && d <= 1); }
  CHECK(facing8({0, -1000}) == 0); CHECK(facing8({1000, 0}) == 2); CHECK(facing8({0, 1000}) == 4); CHECK(facing8({-1000, 0}) == 6);
  Vec2 r = rotate({100000, 0}, 64); CHECK(r.x > -50 && r.x < 50 && r.y > 99000);
}

static void random_grid(NavGrid& g, int w, int h, int pct) {
  g.reset(w, h);
  for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) { u32 r = rnd() % 100; g.set_terrain(x, y, r < (u32)pct ? 0 : r < (u32)pct + 5 ? 1 : 2); }
}

static void test_field_vs_astar() {
  for (int trial = 0; trial < 40; ++trial) {
    NavGrid g; random_grid(g, 40, 30, 25);
    MoveClass cls = (trial & 1) ? MoveClass::Large : MoveClass::Small;
    Cell s{(int)(rnd() % 40), (int)(rnd() % 30)}, e{(int)(rnd() % 40), (int)(rnd() % 30)};
    if (g.blocked(s.x, s.y, cls) || g.blocked(e.x, e.y, cls)) continue;
    FlowField ff; ff.build(g, cls, &e, 1, 4);
    AStarResult a = legacy_astar(g, cls, s, e, 4);
    CHECK(a.found == ff.reachable(s.x, s.y));
    if (a.found) {
      // the field charges the wall penalty on the tile it expands into (start side), A* on the tile entered (goal side)
      u32 ps = g.near_wall(s.x, s.y, cls) ? 4 : 0, pe = g.near_wall(e.x, e.y, cls) ? 4 : 0;
      CHECK(a.cost + ps == ff.cost(s.x, s.y) + pe);
      // following the field from s reaches e in exactly the A* number of steps cost-wise
      int x = s.x, y = s.y, guard = 2000; u32 prev = ff.cost(x, y), walked = 0;
      while (ff.cost(x, y) != 0 && guard--) { int nx, ny; if (!ff.step(x, y, nx, ny)) break; CHECK(ff.cost(nx, ny) < prev); walked += (nx != x && ny != y ? 14 : 10) + (g.near_wall(nx, ny, cls) ? 4 : 0); prev = ff.cost(nx, ny); x = nx; y = ny; }
      CHECK(x == e.x && y == e.y);
      CHECK(walked == a.cost);
    }
  }
}

static void test_original_corner_cut() {
  NavGrid g(10, 10); g.set_terrain(5, 4, 0); g.set_terrain(4, 5, 0);   // diagonal squeeze between (4,4) and (5,5)
  AStarResult a = astar(g, MoveClass::Small, {4, 4}, {5, 5}, 0);
  CHECK(a.found); CHECK(a.tiles.size() == 2);   // the original permits this diagonal
}

static void check_connectivity(const NavGrid& g, Cell start, MoveClass cls) {
  const u64 before = g.state_hash();
  FlowField field; field.build(g, cls, &start, 1);
  for (int y = -1; y <= g.height(); ++y) for (int x = -1; x <= g.width(); ++x)
    CHECK(g.connected(start.x, start.y, x, y, cls) == field.reachable(x, y));
  CHECK(g.state_hash() == before);
}

static void test_connectivity_cache() {
  for (int trial = 0; trial < 12; ++trial) {
    NavGrid g; random_grid(g, 17, 13, 35);
    for (auto cls : {MoveClass::Small, MoveClass::Large, MoveClass::Water}) {
      for (int root = 0; root < 12; ++root)
        check_connectivity(g, {int(rnd() % 19) - 1, int(rnd() % 15) - 1}, cls);
    }
  }
  NavGrid g(9, 7);
  for (int y = 0; y < 7; ++y) g.set_terrain(4, y, 0);
  for (auto cls : {MoveClass::Small, MoveClass::Large, MoveClass::Water})
    check_connectivity(g, {1, 3}, cls);
  CHECK(!g.connected(1, 3, 7, 3, MoveClass::Small));
  g.set_terrain(4, 3, 1);
  CHECK(g.connected(1, 3, 7, 3, MoveClass::Small));
  CHECK(!g.connected(1, 3, 7, 3, MoveClass::Large));
  g.set_terrain(4, 3, 2);
  CHECK(g.connected(1, 3, 7, 3, MoveClass::Large));
  g.add_block(4, 3, 1, 1, 2);
  CHECK(!g.connected(1, 3, 7, 3, MoveClass::Small));
  g.add_block(4, 3, 1, 1, -1);
  CHECK(!g.connected(1, 3, 7, 3, MoveClass::Small));
  g.add_block(4, 3, 1, 1, -1);
  CHECK(g.connected(1, 3, 7, 3, MoveClass::Small));
  for (auto cls : {MoveClass::Small, MoveClass::Large, MoveClass::Water})
    check_connectivity(g, {4, 3}, cls);
  NavGrid copy = g;
  copy.reset(3, 4);
  for (int y = 0; y < 4; ++y) copy.set_terrain(1, y, 0);
  check_connectivity(copy, {0, 0}, MoveClass::Small);
  CHECK(!copy.connected(0, 0, 2, 0, MoveClass::Small));
  CHECK(g.connected(1, 3, 7, 3, MoveClass::Small));
  std::vector<u8> blocked(12, 0);
  copy.load_dat(3, 4, blocked.data());
  check_connectivity(copy, {0, 0}, MoveClass::Small);
  check_connectivity(copy, {0, 0}, MoveClass::Water);
  // Two open diagonal cells cannot connect through blocked orthogonal neighbours.
  copy.reset(2, 2); copy.set_terrain(1, 0, 0); copy.set_terrain(0, 1, 0);
  CHECK(!copy.connected(0, 0, 1, 1, MoveClass::Small));
  check_connectivity(copy, {0, 0}, MoveClass::Small);
}

static u64 run_course(const char* name, int n, int ticks, int* arrived = nullptr, bool check_walls = true) {
  Course c; CHECK(make_course(name, n, c));
  NavGrid g(c.w, c.h); g.load_dat(c.w, c.h, c.dat.data());
  MoveSystem ms(g);
  std::vector<std::vector<u32>> ids(c.groups.size());
  for (const CourseUnit& u : c.units) { UnitSpec sp = unit_spec(u.type); ids[u.group].push_back(ms.add_agent({u.x * kTileFix + kTileFix / 2, u.y * kTileFix + kTileFix / 2}, 18 * kFix, sp.speed_px * kFix, sp.small ? MoveClass::Small : MoveClass::Large)); }
  for (int t = 0; t < ticks; ++t) {
    for (size_t gi = 0; gi < ids.size(); ++gi) if (c.groups[gi].order_tick == t && !ids[gi].empty()) { Cell gc = c.goal_of((int)gi); ms.order_move(ids[gi].data(), (int)ids[gi].size(), {gc.x * kTileFix + kTileFix / 2, gc.y * kTileFix + kTileFix / 2}); }
    ms.tick();
    if (check_walls) for (const Agent& a : ms.agents()) if (g.disc_hits(a.pos, a.radius * 5 / 10, a.cls)) { CHECK(false && "agent inside wall"); check_walls = false; break; }
  }
  { int bad = 0; const auto& ag = ms.agents(); for (size_t i = 0; i < ag.size(); ++i) for (size_t j = i + 1; j < ag.size(); ++j) if (len2(ag[i].pos - ag[j].pos) < (i64)(ag[i].radius + ag[j].radius) * (ag[i].radius + ag[j].radius) * 36 / 100) ++bad; CHECK(bad == 0); if (bad) printf("  %s: %d deeply overlapping pairs\n", name, bad); }
  if (arrived) { int n2 = 0; for (const Agent& a : ms.agents()) if (a.state == AgentState::Arrived) ++n2; *arrived = n2; }
  return ms.state_hash();
}

static void test_courses() {
  struct { const char* c; int n; int ticks; } cases[] = {{"clusters", 30, 700}, {"open", 30, 600}, {"gap1", 30, 900}, {"corr1", 30, 900}, {"maze", 30, 1700}, {"utrap", 30, 700}, {"swap", 30, 700}, {"diag", 30, 700}, {"rooms", 30, 700}, {"park", 30, 900}, {"mixed", 30, 1300}, {"swap1", 30, 1200}};
  for (auto& k : cases) { int arrived = 0; run_course(k.c, k.n, k.ticks, &arrived); CHECK(arrived == k.n); if (arrived != k.n) printf("  %s: %d/%d arrived\n", k.c, arrived, k.n); }
}

static void test_determinism() {
  u64 a = run_course("gap1", 30, 500), b = run_course("gap1", 30, 500);
  CHECK(a == b);
  // Golden value: update only for an intentional algorithm or hash-contract change.
  // Water flow fields and disabled (embarked) agent state join the digest only when present,
  // so this ground-only course keeps the digest it had before the water movement class existed.
  const u64 golden = 0x74aad6e9f83f2c2eull;
  if (a != golden) printf("  movement hash: %016llx\n", (unsigned long long)a);
  CHECK(a == golden);
}

static void test_unreachable_goal() {
  NavGrid g(30, 20); for (int y = 0; y < 20; ++y) for (int x = 0; x < 30; ++x) if (x == 0 || y == 0 || x == 29 || y == 19) g.set_terrain(x, y, 0);
  for (int y = 5; y <= 13; ++y) for (int x = 18; x <= 26; ++x) g.set_terrain(x, y, (x == 18 || x == 26 || y == 5 || y == 13) ? 0 : 2);   // sealed room
  MoveSystem ms(g);
  u32 id = ms.add_agent({5 * kTileFix, 10 * kTileFix}, 18 * kFix, 9 * kFix, MoveClass::Small);
  ms.order_move(&id, 1, {22 * kTileFix, 9 * kTileFix});
  for (int t = 0; t < 400; ++t) ms.tick();
  const Agent& a = ms.agents()[0];
  CHECK(a.state == AgentState::Arrived);
  CHECK(a.pos.x / kTileFix >= 16 && a.pos.x / kTileFix <= 17);   // stopped at the wall nearest to the goal
}

static void test_large_class() {
  NavGrid g(30, 20); for (int y = 0; y < 20; ++y) for (int x = 0; x < 30; ++x) g.set_terrain(x, y, (x == 0 || y == 0 || x == 29 || y == 19) ? 0 : 2);
  for (int y = 1; y < 19; ++y) g.set_terrain(15, y, 0);
  g.set_terrain(15, 10, 1);   // wall whose only door is passable for small units only
  MoveSystem ms(g);
  u32 small = ms.add_agent({5 * kTileFix, 10 * kTileFix}, 18 * kFix, 9 * kFix, MoveClass::Small);
  u32 large = ms.add_agent({5 * kTileFix, 12 * kTileFix}, 18 * kFix, 9 * kFix, MoveClass::Large);
  ms.order_move(&small, 1, {25 * kTileFix, 10 * kTileFix}); ms.order_move(&large, 1, {25 * kTileFix, 12 * kTileFix});
  for (int t = 0; t < 300; ++t) ms.tick();
  CHECK(ms.agents()[small].state == AgentState::Arrived && ms.agents()[small].pos.x > 20 * kTileFix);
  CHECK(ms.agents()[large].pos.x < 15 * kTileFix);   // large unit cannot pass; ends on its side of the wall
}

static u64 run_disconnected_group(bool reverse) {
  NavGrid g(32, 20);
  for (int y = 0; y < 20; ++y) {
    g.set_terrain(10, y, 0);
    g.set_terrain(20, y, 0);
  }
  MoveSystem ms(g);
  std::vector<u32> ids;
  for (int x : {4, 14, 24}) for (int y : {8, 11})
    ids.push_back(ms.add_agent({x * kTileFix + kTileFix / 2, y * kTileFix + kTileFix / 2},
                              18 * kFix, 9 * kFix, MoveClass::Small));
  if (reverse) std::reverse(ids.begin(), ids.end());
  // Exercise both an unreachable first member and a reachable first member.
  // Each region needs its own arrival area, including after a replacement order.
  for (int gx : {28, 2}) {
    ms.order_move(ids.data(), int(ids.size()), {gx * kTileFix + kTileFix / 2, 10 * kTileFix + kTileFix / 2});
    for (const Agent& a : ms.agents()) {
      CHECK(int(a.slot.x / kTileFix) / 10 == int(a.id / 2));
      CHECK(!g.disc_hits(a.slot, a.radius, a.cls));
    }
    for (int t = 0; t < 300; ++t) ms.tick();
    for (const Agent& a : ms.agents()) {
      CHECK(a.state == AgentState::Arrived);
      CHECK(int(a.pos.x / kTileFix) / 10 == int(a.id / 2));
      CHECK(!g.disc_hits(a.pos, a.radius, a.cls));
    }
  }
  return ms.state_hash();
}

static void test_dynamic_block() {
  NavGrid g(30, 20); for (int y = 0; y < 20; ++y) for (int x = 0; x < 30; ++x) g.set_terrain(x, y, (x == 0 || y == 0 || x == 29 || y == 19) ? 0 : 2);
  FlowField ff; Cell goal{25, 10}; ff.build(g, MoveClass::Small, &goal, 1);
  u32 c0 = ff.cost(5, 10);
  g.add_block(14, 1, 2, 18, +1);   // building footprint wall, leaves y=0 and y=19 rows blocked -> sealed
  FlowField ff2; ff2.build(g, MoveClass::Small, &goal, 1);
  CHECK(c0 != FlowField::kInf); CHECK(ff2.cost(5, 10) == FlowField::kInf);
  g.add_block(14, 1, 2, 18, -1);
  FlowField ff3; ff3.build(g, MoveClass::Small, &goal, 1);
  CHECK(ff3.cost(5, 10) == c0);
}

static u64 run_goal_beside_wall() {
  // Nearby floor on the other side of this wall requires a long detour.
  // A move to its left face must keep the destination cluster on that face.
  NavGrid g(32, 30);
  for (int y = 0; y < 26; ++y) g.set_terrain(16, y, 0);
  MoveSystem ms(g);
  std::vector<u32> ids;
  for (int y = 0; y < 5; ++y) for (int x = 0; x < 6; ++x)
    ids.push_back(ms.add_agent({(6 + x) * kTileFix + kTileFix / 2,
                               (8 + y) * kTileFix + kTileFix / 2},
                              18 * kFix, 9 * kFix, MoveClass::Small));
  ms.order_move(ids.data(), int(ids.size()), {15 * kTileFix + kTileFix / 2, 10 * kTileFix + kTileFix / 2});
  for (const Agent& a : ms.agents()) CHECK(a.slot.x < 16 * kTileFix);
  // A 150-tick budget includes the approach and crowd settling. Previously
  // slots across the wall delayed final settlement until tick 168.
  for (int t = 0; t < 150; ++t) ms.tick();
  int arrived = 0;
  for (const Agent& a : ms.agents()) {
    if (a.state == AgentState::Arrived) ++arrived;
    CHECK(a.pos.x < 16 * kTileFix);
    CHECK(!g.disc_hits(a.pos, a.radius / 2, a.cls));
  }
  if (arrived != int(ids.size())) printf("  wall-side cluster: %d/%zu arrived\n", arrived, ids.size());
  CHECK(arrived == int(ids.size()));
  return ms.state_hash();
}

static void test_random_stress() {
  int total = 0, settled = 0;
  for (int trial = 0; trial < 12; ++trial) {
    NavGrid g; random_grid(g, 50, 40, 18);
    for (int x = 0; x < 50; ++x) { g.set_terrain(x, 0, 0); g.set_terrain(x, 39, 0); }
    for (int y = 0; y < 40; ++y) { g.set_terrain(0, y, 0); g.set_terrain(49, y, 0); }
    MoveSystem ms(g);
    std::vector<u32> ids; int guard = 0;
    while ((int)ids.size() < 16 && guard++ < 2000) {
      int x = 1 + (int)(rnd() % 48), y = 1 + (int)(rnd() % 38);
      if (g.blocked(x, y, MoveClass::Large)) continue;
      Vec2 p{x * kTileFix + kTileFix / 2, y * kTileFix + kTileFix / 2}; bool ok = true;
      for (u32 j : ids) if (len2(ms.agents()[j].pos - p) < (i64)40 * kFix * 40 * kFix) ok = false;
      if (ok) ids.push_back(ms.add_agent(p, 18 * kFix, (6 + (int)(rnd() % 10)) * kFix, (rnd() & 1) ? MoveClass::Small : MoveClass::Large));
    }
    int gx, gy; do { gx = 1 + (int)(rnd() % 48); gy = 1 + (int)(rnd() % 38); } while (g.blocked(gx, gy, MoveClass::Large));
    ms.order_move(ids.data(), (int)ids.size(), {gx * kTileFix + kTileFix / 2, gy * kTileFix + kTileFix / 2});
    for (int t = 0; t < 1500; ++t) {
      ms.tick();
      for (const Agent& a : ms.agents()) if (g.disc_hits(a.pos, a.radius * 5 / 10, a.cls)) { CHECK(false && "stress: agent inside wall"); t = 1500; break; }
    }
    for (const Agent& a : ms.agents()) { ++total; if (a.state == AgentState::Arrived) ++settled; }
  }
  printf("  stress: %d/%d agents settled\n", settled, total);
  CHECK(settled * 100 >= total * 90);
}

static Vec2 centre(int x, int y) { return {x * kTileFix + kTileFix / 2, y * kTileFix + kTileFix / 2}; }

static u64 run_unstick(const char* name, bool enabled) {
  Course c; CHECK(make_course(name, 10, c));
  NavGrid grid; grid.load_dat(c.w, c.h, c.dat.data());
  MoverConfig config; config.unit_unstick = enabled;
  MoveSystem mover(grid, config);
  std::vector<std::vector<u32>> groups(c.groups.size());
  for (const CourseUnit& unit : c.units)
    groups[unit.group].push_back(mover.add_agent(centre(unit.x, unit.y), 18 * kFix, 9 * kFix, MoveClass::Small));
  for (size_t i = 0; i < groups.size(); ++i) if (c.groups[i].order_tick >= 0)
    mover.order_move(groups[i].data(), int(groups[i].size()), centre(c.groups[i].goal.x, c.groups[i].goal.y));
  std::vector<int> arrivals(c.units.size(), -1);
  for (int tick = 1; tick <= 1200; ++tick) {
    mover.tick();
    for (const Agent& a : mover.agents()) {
      CHECK(!grid.disc_hits(a.pos, a.radius / 2, a.cls));
      if (c.groups[c.units[a.id].group].order_tick >= 0 && arrivals[a.id] < 0 && length(a.pos - a.slot) <= 2 * kFix)
        arrivals[a.id] = tick;
    }
  }
  if (enabled) {
    for (const Agent& a : mover.agents()) if (c.groups[c.units[a.id].group].order_tick >= 0) CHECK(arrivals[a.id] >= 0);
    if (!strcmp(name, "unstick_forest")) CHECK(mover.stats.swaps >= 2);
    if (!strcmp(name, "unstick_box")) CHECK(mover.stats.sidesteps > 0);
  }
  return mover.state_hash();
}

static void test_unstick_route_choice() {
  for (bool occupied : {false, true}) {
    NavGrid grid(24, 16); MoverConfig config; config.unit_unstick = true;
    MoveSystem mover(grid, config);
    u32 id = mover.add_agent(centre(5, 7), 18 * kFix, 9 * kFix, MoveClass::Small);
    if (occupied) mover.add_agent(centre(7, 7), 18 * kFix, 9 * kFix, MoveClass::Small);
    mover.order_move(&id, 1, centre(16, 7)); mover.tick();
    const Agent& a = mover.agents()[id];
    if (occupied) {
      CHECK(mover.stats.repaths > 0);
      CHECK(!a.local_path.empty());
      CHECK(a.pos.y != centre(5, 7).y); // occupied straight passage chooses a side route
    } else {
      CHECK(a.local_path.empty());
      CHECK(a.pos.y == centre(5, 7).y && a.pos.x > centre(5, 7).x);
    }
  }
}

static void test_unstick_relocation() {
  NavGrid grid(20, 15);
  MoveSystem mover(grid); mover.set_unit_unstick(true);
  u32 id = mover.add_agent(centre(5, 7), 18 * kFix, 9 * kFix, MoveClass::Small);
  for (int y = 6; y <= 8; ++y) for (int x = 4; x <= 6; ++x) if (x != 5 || y != 7) {
    auto blocker = mover.add_agent(centre(x, y), 23 * kFix, 9 * kFix, MoveClass::Small, 1);
    mover.agents_mut()[blocker].hold = true;
  }
  std::vector<Vec2> positions; for (const Agent& a : mover.agents()) positions.push_back(a.pos);
  mover.order_move(&id, 1, centre(16, 7));
  // A newly inserted footprint must be excluded from emergency destinations.
  grid.add_block(7, 7, 1, 1, 1);
  for (int tick = 0; tick < 600; ++tick) mover.tick();
  CHECK(mover.stats.relocations > 0);
  CHECK(mover.stats.swaps == 0 && mover.stats.sidesteps == 0);
  CHECK(mover.agents()[id].state == AgentState::Arrived);
  for (const Agent& a : mover.agents()) {
    CHECK(!grid.disc_hits(a.pos, a.radius, a.cls));
    if (a.id != id) CHECK(len2(a.pos - positions[a.id]) == 0);
  }
  mover.set_unit_unstick(false);
  CHECK(mover.agents()[id].local_path.empty() && mover.agents()[id].unstick_ticks == 0);
}

static void test_dense_unstick_arrival() {
  NavGrid grid(40, 28); MoverConfig config; config.unit_unstick = true;
  MoveSystem mover(grid, config);
  std::vector<u32> ids;
  for (int y = 10; y < 14; ++y) for (int x = 3; x < 7; ++x)
    ids.push_back(mover.add_agent({(x * 48 + 24) * kFix, (y * 48 + 24) * kFix}, 14 * kFix, 8 * kFix, MoveClass::Small));
  const Vec2 goal{1560 * kFix, 600 * kFix};
  mover.order_move(ids.data(), int(ids.size()), goal);
  for (int tick = 0; tick < 900; ++tick) mover.tick();
  for (const Agent& a : mover.agents()) {
    CHECK(a.state == AgentState::Arrived);
    CHECK(length(a.pos - goal) <= 3 * kTileFix);
    CHECK(!grid.disc_hits(a.pos, a.radius, a.cls));
  }
}

static void test_route_cache() {
  RouteCache cache;
  auto compare = [&](const NavGrid& grid, MoveClass cls, Cell start, Cell goal, int penalty) {
    const auto expected = legacy_astar(grid, cls, start, goal, penalty);
    for (int repetition = 0; repetition < 2; ++repetition) {
      const auto before = grid.state_hash();
      const auto actual = cache.query(grid, cls, start, goal, penalty);
      CHECK(grid.state_hash() == before);
      CHECK(actual.found == expected.found && actual.cost == expected.cost && actual.expanded == expected.expanded);
      CHECK(actual.tiles.size() == expected.tiles.size());
      for (size_t i = 0; i < std::min(actual.tiles.size(), expected.tiles.size()); ++i)
        CHECK(actual.tiles[i].x == expected.tiles[i].x && actual.tiles[i].y == expected.tiles[i].y);
      CHECK(cache.size() <= RouteCache::kEntryBudget && cache.bytes() <= RouteCache::kByteBudget);
    }
  };
  NavGrid grid(20, 18);
  for (int trial = 0; trial < 180; ++trial) {
    grid.set_terrain(int(rnd() % 20), int(rnd() % 18), u8(rnd() % 3));
    for (auto cls : {MoveClass::Small, MoveClass::Large, MoveClass::Water})
      compare(grid, cls, {2, 2}, {int(rnd() % 20), int(rnd() % 18)}, trial % 7);
  }
  auto first = grid, second = grid;
  CHECK(first.same_query_state(grid) && second.same_query_state(grid));
  first.add_block(3, 3, 4, 4, 1); second.add_block(12, 8, 4, 4, 1);
  CHECK(first.version() == second.version());
  CHECK(!first.same_query_state(second) && !first.same_query_state(grid));
  for (const auto* occupied : {&first, &second, &grid})
    compare(*occupied, MoveClass::Small, {2, 2}, {15, 12}, 4);
  first.add_block(3, 3, 4, 4, -1);
  compare(first, MoveClass::Small, {2, 2}, {15, 12}, 4);
  NavGrid counted(20, 18);
  counted.add_block(3, 3, 2, 2, 1);
  compare(counted, MoveClass::Small, {2, 2}, {15, 12}, 4);
  const size_t entries = cache.size();
  const auto passability_hash = counted.passability_hash(), state_hash = counted.state_hash();
  counted.add_block(3, 3, 2, 2, 1);
  CHECK(counted.passability_hash() == passability_hash && counted.state_hash() != state_hash);
  compare(counted, MoveClass::Small, {2, 2}, {15, 12}, 4);
  CHECK(cache.size() == entries);
  counted.add_block(3, 3, 2, 2, -1);
  counted.add_block(3, 3, 2, 2, -1);
  compare(counted, MoveClass::Small, {2, 2}, {15, 12}, 4);
  grid = NavGrid(20, 18);
  compare(grid, MoveClass::Small, {2, 2}, {15, 12}, 4);
  cache.clear();
  NavGrid medium(160, 160);
  for (int trial = 0; trial < 80; ++trial) {
    medium.set_terrain(20 + trial, 100, 0);
    compare(medium, MoveClass::Small, {2, 2}, {8, 8}, 4);
  }
  CHECK(cache.size() < 80); // Payload budget evicts entries before the count limit.
  NavGrid oversized(1200, 1200);
  compare(oversized, MoveClass::Small, {2, 2}, {3, 3}, 4);
  cache.clear(); CHECK(cache.size() == 0 && cache.bytes() == 0);
}

static void test_blocked_goal_bound() {
  for (int trial = 0; trial < 120; ++trial) {
    NavGrid grid; random_grid(grid, 32, 28, 25);
    const Cell start{int(rnd() % 32), int(rnd() % 28)}, goal{int(rnd() % 32), int(rnd() % 28)};
    for (auto cls : {MoveClass::Small, MoveClass::Large, MoveClass::Water}) {
      const int penalty = trial % 9;
      const auto before = legacy_astar(grid, cls, start, goal, penalty, true);
      const auto after = legacy_astar(grid, cls, start, goal, penalty);
      CHECK(before.found == after.found && before.cost == after.cost);
      CHECK(after.expanded <= before.expanded && after.tiles.size() == before.tiles.size());
      for (size_t i = 0; i < std::min(before.tiles.size(), after.tiles.size()); ++i)
        CHECK(before.tiles[i].x == after.tiles[i].x && before.tiles[i].y == after.tiles[i].y);
    }
  }
  NavGrid grid(80, 60);
  grid.add_block(40, 30, 1, 1, 1);
  const auto before = legacy_astar(grid, MoveClass::Small, {39, 30}, {40, 30}, 4, true);
  const auto after = legacy_astar(grid, MoveClass::Small, {39, 30}, {40, 30});
  CHECK(!after.found && after.tiles.size() == 1 && after.cost == 0);
  CHECK(after.expanded == 1 && before.expanded > 4000);
}

static void test_wall_cache() {
  auto compare = [&](const NavGrid& grid) {
    const auto hash = grid.state_hash();
    for (auto cls : {MoveClass::Small, MoveClass::Large, MoveClass::Water})
      for (int y = -1; y <= grid.height(); ++y) for (int x = -1; x <= grid.width(); ++x) {
        bool expected = false;
        for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx)
          if (dx || dy) expected |= grid.blocked(x + dx, y + dy, cls);
        CHECK(grid.near_wall(x, y, cls) == expected);
        CHECK(grid.near_wall(x, y, cls) == expected);
      }
    CHECK(grid.state_hash() == hash);
  };
  NavGrid grid(12, 10);
  compare(grid);
  for (int i = 0; i < 12; ++i) {
    grid.set_terrain(i, 4, u8(i % 3)); compare(grid);
    grid.add_block(i, 5, 2, 2, 1); compare(grid);
    auto copy = grid;
    copy.add_block(0, 0, 3, 3, 1); grid.add_block(8, 7, 3, 3, 1);
    CHECK(copy.version() == grid.version()); compare(copy); compare(grid);
    grid.add_block(i, 5, 2, 2, -1); compare(grid);
  }
  grid.reset(7, 9); compare(grid);
}

static void test_integration_cache() {
  auto compare = [&](const NavGrid& grid, MoveClass cls, std::vector<Cell> goals, int penalty) {
    auto fresh = grid.query_snapshot();
    FlowField expected; expected.build(fresh, cls, goals.data(), int(goals.size()), penalty);
    for (int repetition = 0; repetition < 2; ++repetition) {
      FlowField actual; actual.build(grid, cls, goals.data(), int(goals.size()), penalty);
      CHECK(actual.state_hash() == expected.state_hash() && actual.version() == grid.version());
      for (int y = 0; y < grid.height(); ++y) for (int x = 0; x < grid.width(); ++x) {
        CHECK(actual.cost(x, y) == expected.cost(x, y));
        int ax = 0, ay = 0, ex = 0, ey = 0;
        CHECK(actual.step(x, y, ax, ay) == expected.step(x, y, ex, ey));
        CHECK(ax == ex && ay == ey);
      }
      CHECK(grid.integration_cache_bytes() <= FlowField::kCacheByteBudget);
      CHECK(grid.integration_cache_size() <= FlowField::kCacheEntryBudget);
    }
  };
  NavGrid grid(18, 16);
  for (int i = 0; i < 12; ++i) {
    grid.set_terrain(i, 7, u8(i % 3));
    for (auto cls : {MoveClass::Small, MoveClass::Large, MoveClass::Water})
      compare(grid, cls, {{4, 4}, {13, 11}}, i % 5);
  }
  auto first = grid, second = grid;
  first.add_block(2, 2, 4, 4, 1); second.add_block(10, 8, 4, 4, 1);
  CHECK(first.version() == second.version());
  compare(first, MoveClass::Small, {{4, 4}}, 4);
  compare(second, MoveClass::Small, {{4, 4}}, 4);
  compare(grid, MoveClass::Small, {{4, 4}}, 4);
  NavGrid counted(18, 16);
  counted.add_block(6, 6, 2, 2, 1);
  compare(counted, MoveClass::Small, {{4, 4}}, 4);
  const auto entries = counted.integration_cache_size();
  counted.add_block(6, 6, 2, 2, 1);
  compare(counted, MoveClass::Small, {{4, 4}}, 4);
  CHECK(counted.integration_cache_size() == entries);
  counted.add_block(6, 6, 2, 2, -1);
  counted.add_block(6, 6, 2, 2, -1);
  compare(counted, MoveClass::Small, {{4, 4}}, 4);
  grid.reset(5, 7); compare(grid, MoveClass::Small, {{4, 4}}, 4);
  NavGrid small(2, 2);
  for (int penalty = 0; penalty < 140; ++penalty) {
    FlowField field; field.build(small, MoveClass::Small, nullptr, 0, penalty);
    CHECK(small.integration_cache_size() <= FlowField::kCacheEntryBudget);
  }
  CHECK(small.integration_cache_size() == FlowField::kCacheEntryBudget);
  NavGrid medium(384, 384);
  for (int penalty = 0; penalty < 32; ++penalty) {
    FlowField field; field.build(medium, MoveClass::Small, nullptr, 0, penalty);
    CHECK(medium.integration_cache_bytes() <= FlowField::kCacheByteBudget);
  }
  CHECK(medium.integration_cache_size() < 32);
  NavGrid large(2300, 2000);
  FlowField field; field.build(large, MoveClass::Small, nullptr, 0);
  CHECK(large.integration_cache_size() == 0);
}

int main() {
  test_integration_cache();
  test_wall_cache();
  test_blocked_goal_bound();
  test_route_cache();
  test_connectivity_cache();
  test_math(); test_field_vs_astar(); test_original_corner_cut(); test_courses(); test_determinism(); test_unreachable_goal(); test_large_class(); test_dynamic_block();
  const u64 wall_run = run_goal_beside_wall();
  CHECK(wall_run == run_goal_beside_wall());
  for (bool reverse : {false, true}) {
    const u64 disconnected = run_disconnected_group(reverse);
    CHECK(disconnected == run_disconnected_group(reverse));
  }
  for (const char* name : {"unstick_column", "unstick_box", "unstick_forest", "unstick_stationary"})
    for (bool enabled : {false, true}) CHECK(run_unstick(name, enabled) == run_unstick(name, enabled));
  test_unstick_route_choice();
  test_unstick_relocation();
  test_dense_unstick_arrival();
  test_random_stress();
  printf("%d checks, %d failed\n", g_checks, g_fail);
  return g_fail ? 1 : 0;
}
