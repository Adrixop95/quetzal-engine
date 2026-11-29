#include "astar.hpp"
#include "wave.hpp"
#include <algorithm>
#include <cstdlib>
#include <utility>
#include <queue>

namespace aztec::path {

namespace {
constexpr int kDx[8] = {1, -1, 0, 0, 1, 1, -1, -1};
constexpr int kDy[8] = {0, 0, 1, -1, 1, -1, 1, -1};
constexpr u32 kStep[8] = {10, 10, 10, 10, 14, 14, 14, 14};
inline u32 octile(int dx, int dy) { dx = dx < 0 ? -dx : dx; dy = dy < 0 ? -dy : dy; int mn = dx < dy ? dx : dy, mx = dx < dy ? dy : dx; return (u32)(14 * mn + 10 * (mx - mn)); }
}  // namespace

AStarResult legacy_astar(const NavGrid& g, MoveClass cls, Cell start, Cell goal, int wall_penalty, bool exhaustive) {
  AStarResult res;
  const int w = g.width(), h = g.height();
  if (g.blocked(start.x, start.y, cls) || !g.in_bounds(goal.x, goal.y)) return res;
  std::vector<u32> gc((size_t)w * h, 0xffffffffu);
  std::vector<i32> parent((size_t)w * h, -1);
  struct Node { u32 f, g, idx; bool operator<(const Node& o) const { if (f != o.f) return f > o.f; if (g != o.g) return g < o.g; return idx > o.idx; } };
  std::priority_queue<Node> open;
  auto I = [&](int x, int y) { return (u32)(y * w + x); };
  gc[I(start.x, start.y)] = 0; open.push({octile(goal.x - start.x, goal.y - start.y), 0, I(start.x, start.y)});
  u32 bestIdx = I(start.x, start.y); u32 bestH = octile(goal.x - start.x, goal.y - start.y);
  const bool goal_ok = !g.blocked(goal.x, goal.y, cls);
  // A blocked goal cannot improve beyond the nearest passable tile's octile
  // distance. Stop when that lower bound is reached, keeping the original
  // first-on-ties endpoint and path. Consistent, non-overflowing costs ensure
  // that its parent chain cannot improve later in the exhaustive search.
  const bool bounded = !exhaustive && !goal_ok && wall_penalty >= 0 &&
      u64(w) * u64(h) <= 0xfffffffeu / (u64(wall_penalty) + 28);
  u32 nearest = 10;
  if (bounded) {
    u32 candidate = bestH;
    // Beyond a searched square, octile distance is at least 10*(radius+1).
    // Limit this probe so a large impassable area cannot make it more costly
    // than the search it accelerates. An unattained lower bound is harmless.
    for (int radius = 1; radius <= 8; ++radius) {
      for (int y = std::max(0, goal.y - radius); y <= std::min(h - 1, goal.y + radius); ++y)
        for (int x = std::max(0, goal.x - radius); x <= std::min(w - 1, goal.x + radius); ++x)
          if (std::max(std::abs(x - goal.x), std::abs(y - goal.y)) == radius && !g.blocked(x, y, cls))
            candidate = std::min(candidate, octile(goal.x - x, goal.y - y));
      nearest = std::min(candidate, u32((radius + 1) * 10));
      if (candidate <= u32((radius + 1) * 10)) break;
    }
  }
  while (!open.empty()) {
    Node n = open.top(); open.pop();
    if (n.g != gc[n.idx]) continue;
    ++res.expanded;
    int x = (int)(n.idx % w), y = (int)(n.idx / w);
    u32 hh = octile(goal.x - x, goal.y - y);
    if (hh < bestH) { bestH = hh; bestIdx = n.idx; }
    if (goal_ok && x == goal.x && y == goal.y) { bestIdx = n.idx; res.found = true; break; }
    if (bounded && hh == nearest) break;
    for (int d = 0; d < 8; ++d) {
      int nx = x + kDx[d], ny = y + kDy[d];
      if (g.blocked(nx, ny, cls)) continue;
      if (d >= 4 && (g.blocked(x + kDx[d], y, cls) || g.blocked(x, y + kDy[d], cls))) continue;
      u32 ng = n.g + kStep[d] + (wall_penalty && g.near_wall(nx, ny, cls) ? (u32)wall_penalty : 0);
      u32 ni = I(nx, ny);
      if (ng < gc[ni]) { gc[ni] = ng; parent[ni] = (i32)n.idx; open.push({ng + octile(goal.x - nx, goal.y - ny), ng, ni}); }
    }
  }
  res.cost = gc[bestIdx];
  for (i32 i = (i32)bestIdx; i >= 0; i = parent[i]) res.tiles.push_back({i % w, i / w});
  for (size_t a = 0, b = res.tiles.size(); a + 1 < b; ++a, --b) { Cell t = res.tiles[a]; res.tiles[a] = res.tiles[b - 1]; res.tiles[b - 1] = t; }
  return res;
}

AStarResult astar(const NavGrid& g, MoveClass cls, Cell start, Cell goal, int wall_penalty) {
  if (cls == MoveClass::Water) return legacy_astar(g, cls, start, goal, wall_penalty);
  auto wave = wave_search(g, cls, start, goal);
  AStarResult result;
  result.found = wave.found && !wave.extraction_failed;
  result.expanded = wave.expanded;
  if (wave.tiles.size() >= 2) {
    Cell end = wave.tiles.back();
    result.cost = (wave.cells[size_t(end.y) * g.width() + end.x] >> 4) - 2;
  }
  result.tiles = std::move(wave.tiles);
  return result;
}

AStarResult RouteCache::query(const NavGrid& grid, MoveClass cls, Cell start, Cell goal, int penalty) {
  const u64 fingerprint = grid.passability_hash();
  for (auto it = entries_.begin(); it != entries_.end(); ++it) {
    const auto& entry = *it;
    if (entry.snapshot->fingerprint == fingerprint && entry.cls == cls && entry.penalty == penalty &&
        entry.start.x == start.x && entry.start.y == start.y && entry.goal.x == goal.x && entry.goal.y == goal.y &&
        (entry.snapshot->grid.same_query_state(grid) || entry.snapshot->grid.same_passability(grid))) {
      auto result = entry.result;
      entries_.splice(entries_.end(), entries_, it);
      return result;
    }
  }
  auto result = legacy_astar(grid, cls, start, goal, penalty);
  const size_t grid_bytes = size_t(grid.width()) * grid.height() * (sizeof(u8) + sizeof(u16));
  const size_t bytes = result.tiles.size() * sizeof(Cell);
  // Large maps still use the original query without retaining an oversized snapshot.
  if (grid_bytes > kByteBudget || bytes > kByteBudget - grid_bytes) return result;
  std::shared_ptr<Snapshot> snapshot;
  for (const auto& entry : entries_)
    if (entry.snapshot->fingerprint == fingerprint &&
        (entry.snapshot->grid.same_query_state(grid) || entry.snapshot->grid.same_passability(grid))) {
      snapshot = entry.snapshot; break;
    }
  if (!snapshot) snapshot = std::make_shared<Snapshot>(Snapshot{fingerprint, grid.query_snapshot(), grid_bytes});
  while (!entries_.empty() && (entries_.size() >= kEntryBudget ||
         bytes_ + bytes + (snapshot->entries ? 0 : grid_bytes) > kByteBudget)) {
    auto& oldest = entries_.front();
    bytes_ -= oldest.bytes;
    if (--oldest.snapshot->entries == 0) bytes_ -= oldest.snapshot->bytes;
    entries_.pop_front();
  }
  entries_.push_back({snapshot, cls, start, goal, penalty, result, bytes});
  if (snapshot->entries++ == 0) bytes_ += grid_bytes;
  bytes_ += bytes;
  return result;
}

std::vector<Vec2> smooth_path(const NavGrid& g, MoveClass cls, const std::vector<Cell>& tiles, i32 radius) {
  std::vector<Vec2> out;
  if (tiles.empty()) return out;
  auto C = [](Cell c) { return Vec2{c.x * kTileFix + kTileFix / 2, c.y * kTileFix + kTileFix / 2}; };
  size_t i = 0; out.push_back(C(tiles[0]));
  while (i + 1 < tiles.size()) {
    size_t j = tiles.size() - 1;
    while (j > i + 1 && !g.segment_clear(C(tiles[i]), C(tiles[j]), radius, cls)) --j;
    out.push_back(C(tiles[j])); i = j;
  }
  return out;
}

}  // namespace aztec::path
