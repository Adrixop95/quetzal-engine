#include "flowfield.hpp"
#include <list>

namespace aztec::path {

struct FieldCache {
  struct Snapshot {
    u64 fingerprint;
    NavGrid grid;
    size_t bytes, entries = 0;
  };
  struct Entry {
    std::shared_ptr<Snapshot> snapshot;
    std::shared_ptr<const u8> identity;
    u32 version;
    MoveClass cls;
    int penalty;
    std::vector<Cell> goals;
    std::vector<u32> costs;
    u64 hash;
    size_t bytes;
  };
  std::list<Entry> entries;
  size_t bytes = 0;
};

size_t NavGrid::integration_cache_bytes() const { return fields_ ? fields_->bytes : 0; }
size_t NavGrid::integration_cache_size() const { return fields_ ? fields_->entries.size() : 0; }

namespace {
constexpr int kDx[8] = {1, -1, 0, 0, 1, 1, -1, -1};
constexpr int kDy[8] = {0, 0, 1, -1, 1, -1, 1, -1};
constexpr u32 kStep[8] = {10, 10, 10, 10, 14, 14, 14, 14};
u64 field_hash(int w, int h, MoveClass cls, u32 version, const std::vector<u32>& costs) {
  u64 hash = 1469598103934665603ull;
  auto mix = [&](u64 value) { hash = (hash ^ value) * 1099511628211ull; };
  mix(w); mix(h); mix(u32(cls)); mix(version); mix(costs.size());
  for (u32 value : costs) mix(value);
  return hash;
}
}  // namespace

void FlowField::build(const NavGrid& g, MoveClass cls, const Cell* goals, int ngoals, int wall_penalty) {
  w_ = g.width(); h_ = g.height(); cls_ = cls; grid_ = &g; version_ = g.version();
  // Retain only pure matrix data. In particular, a reused field must borrow
  // the current grid rather than the grid of the original query.
  const size_t bytes = size_t(w_) * h_ * sizeof(u32) + (ngoals > 0 ? size_t(ngoals) * sizeof(Cell) : 0);
  const size_t grid_bytes = size_t(w_) * h_ * (sizeof(u8) + sizeof(u16));
  const bool cacheable = ngoals >= 0 && bytes <= kCacheByteBudget && grid_bytes <= kCacheByteBudget - bytes;
  const u64 fingerprint = cacheable ? g.passability_hash() : 0;
  if (cacheable) {
    if (!g.fields_) g.fields_ = std::make_shared<FieldCache>();
    auto& cache = *g.fields_;
    for (auto it = cache.entries.begin(); it != cache.entries.end(); ++it) {
      if (it->cls != cls ||
          it->penalty != wall_penalty || it->goals.size() != size_t(ngoals)) continue;
      bool same = true;
      for (int i = 0; i < ngoals; ++i)
        same &= it->goals[size_t(i)].x == goals[i].x && it->goals[size_t(i)].y == goals[i].y;
      if (!same) continue;
      if (!(it->identity == g.query_identity_ && it->version == version_) &&
          (it->snapshot->fingerprint != fingerprint || !it->snapshot->grid.same_passability(g))) continue;
      cost_ = it->costs;
      state_hash_ = it->version == version_ ? it->hash : field_hash(w_, h_, cls_, version_, cost_);
      it->identity = g.query_identity_; it->version = version_; it->hash = state_hash_;
      cache.entries.splice(cache.entries.end(), cache.entries, it);
      return;
    }
  }
  cost_.assign((size_t)w_ * h_, kInf);
  const u32 kMaxStep = 14 + (u32)wall_penalty;
  std::vector<std::vector<u32>> buckets(kMaxStep + 1);
  u32 cur = 0, pending = 0;
  for (int i = 0; i < ngoals; ++i) {
    int x = goals[i].x, y = goals[i].y;
    if (g.blocked(x, y, cls) && !g.nearest_free(x, y, cls, x, y)) continue;
    u32& c = cost_[(size_t)y * w_ + x];
    if (c == 0) continue;
    c = 0; buckets[0].push_back((u32)(y * w_ + x)); ++pending;
  }
  while (pending) {
    auto& b = buckets[cur % buckets.size()];
    for (size_t bi = 0; bi < b.size(); ++bi) {          // b may grow only for step-cost 0 (never), so index loop is safe
      u32 idx = b[bi]; --pending;
      if (cost_[idx] != cur) continue;                   // stale
      int x = (int)(idx % w_), y = (int)(idx / w_);
      for (int d = 0; d < 8; ++d) {
        int nx = x + kDx[d], ny = y + kDy[d];
        if (g.blocked(nx, ny, cls)) continue;
        if (d >= 4 && (g.blocked(x + kDx[d], y, cls) || g.blocked(x, y + kDy[d], cls))) continue;   // no corner cutting
        u32 step = kStep[d] + (wall_penalty && g.near_wall(nx, ny, cls) ? (u32)wall_penalty : 0);
        u32 nc = cur + step;
        u32& cc = cost_[(size_t)ny * w_ + nx];
        if (nc < cc) { cc = nc; buckets[nc % buckets.size()].push_back((u32)(ny * w_ + nx)); ++pending; }
      }
    }
    b.clear();
    ++cur;
  }
  // Costs are immutable until the next build; cache their digest off the tick path.
  state_hash_ = field_hash(w_, h_, cls_, version_, cost_);
  if (cacheable) {
    auto& cache = *g.fields_;
    std::shared_ptr<FieldCache::Snapshot> snapshot;
    for (const auto& entry : cache.entries)
      if (entry.snapshot->fingerprint == fingerprint &&
          (entry.snapshot->grid.same_query_state(g) || entry.snapshot->grid.same_passability(g))) {
        snapshot = entry.snapshot; break;
      }
    if (!snapshot) snapshot = std::make_shared<FieldCache::Snapshot>(FieldCache::Snapshot{fingerprint, g.query_snapshot(), grid_bytes});
    while (!cache.entries.empty() && (cache.entries.size() >= kCacheEntryBudget ||
           cache.bytes + bytes + (snapshot->entries ? 0 : grid_bytes) > kCacheByteBudget)) {
      auto& oldest = cache.entries.front(); cache.bytes -= oldest.bytes;
      if (--oldest.snapshot->entries == 0) cache.bytes -= oldest.snapshot->bytes;
      cache.entries.pop_front();
    }
    std::vector<Cell> saved_goals;
    if (ngoals > 0) saved_goals.assign(goals, goals + ngoals);
    cache.entries.push_back({snapshot, g.query_identity_, version_, cls, wall_penalty, std::move(saved_goals), cost_, state_hash_, bytes});
    if (snapshot->entries++ == 0) cache.bytes += grid_bytes;
    cache.bytes += bytes;
  }
}

bool FlowField::step(int x, int y, int& nx, int& ny) const {
  if (!reachable(x, y) || cost(x, y) == 0) return false;
  u32 best = kInf; bool found = false;
  for (int d = 0; d < 8; ++d) {
    int tx = x + kDx[d], ty = y + kDy[d];
    if (!in_bounds(tx, ty)) continue;
    u32 c = cost(tx, ty);
    if (c == kInf) continue;
    // Compare complete edges: a diagonal must earn its extra cost. The
    // current tile wall penalty is shared by all outgoing choices.
    u32 candidate = c + kStep[d];
    if (candidate >= best) continue;
    if (d >= 4 && (grid_->blocked(x + kDx[d], y, cls_) || grid_->blocked(x, y + kDy[d], cls_))) continue;
    best = candidate; nx = tx; ny = ty; found = true;
  }
  return found;
}

bool FlowField::closest_reachable(int x, int y, int& ox, int& oy) const {
  i64 best = -1;
  for (int ty = 0; ty < h_; ++ty)
    for (int tx = 0; tx < w_; ++tx) {
      if (cost(tx, ty) == kInf) continue;
      i64 d = (i64)(tx - x) * (tx - x) + (i64)(ty - y) * (ty - y);
      if (best < 0 || d < best) { best = d; ox = tx; oy = ty; }
    }
  return best >= 0;
}

}  // namespace aztec::path
