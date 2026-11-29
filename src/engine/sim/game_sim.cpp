#include "engine/sim/game_sim.hpp"

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <map>
#include <stdexcept>

#include "engine/world/type_info.hpp"
#include "engine/world/object_state.hpp"
#include "engine/sim/sight.hpp"
#include "engine/sim/sound.hpp"
#include "engine/world/visibility.hpp"

namespace aztec::engine {

namespace {
constexpr int kAnimIdle = 0, kAnimMove = 1, kAnimAttack = 2, kAnimDie = 3;
inline int px(Fixed f) { return f >> 8; }
// F-TRANSPORT-COMBAT: zero-maximum vessel controllers are not ordinary damage
// recipients. Native eligibility still needs measurement; script cleanup remains
// available without inventing vessel health. See playthrough_missions_1_5.md.
bool damageable(const Object& o) { return !is_transport(o.type) || o.hp_max > 0; }
inline int64_t d2(const Object& a, const Object& b) {
  int64_t dx = px(a.cur_x) - px(b.cur_x), dy = px(a.cur_y) - px(b.cur_y);
  return dx * dx + dy * dy;
}
// V: Marine chase retention uses the reference pixel-distance approximation.
// Target assignment itself still uses the engine's nearest-visible policy.
int pursuit_distance(const Object& a, const Object& b) {
  int x = std::abs(px(a.cur_x) - px(b.cur_x)), y = std::abs(px(a.cur_y) - px(b.cur_y));
  const int longest = std::max(x,y), short_weight = std::min(x,y) * 3 / 2;
  return longest + short_weight / 4 + short_weight / 64 - longest / 128 - longest / 32;
}
int64_t weapon_reach(const TypeRules& source, const TypeRules& target, const WeaponResult& shot) {
  if (source.weapon_id < 0) {
    // G: preserve the existing asset-free geometry when no descriptor weapon is available.
    const int extent = target.structure ? std::max(target.foot_w, target.foot_h) * 24 : target.radius_px;
    return int64_t(shot.range_px) + extent + (source.mobile ? source.radius_px : 0);
  }
  return int64_t(shot.range_px) + (shot.edge_range ? source.combat_radius() + target.combat_radius() : 0);
}
bool weapon_in_range(const TypeRules& source, int64_t dx, int64_t dy, int64_t reach) {
  return source.weapon_id < 0 ? dx * dx + dy * dy <= reach * reach : combat_distance(dx, dy) <= reach;
}
// 8-direction facing from a vector: 0 = east, counter-clockwise (2 = north), as used by the animation tables.
int facing_from(int dx, int dy) {
  if (dx == 0 && dy == 0) return -1;
  int a = path::angle_of(dx, dy);          // 256-step, 0 = +x, clockwise on screen (64 = down)
  return ((256 - a + 16) >> 5) & 7;
}
Order resumed_order(uint8_t resume) {
  return resume == 3 ? Order::Follow : resume == 2 ? Order::Move : resume == 1 ? Order::AttackMove : Order::Idle;
}

bool contains_point(const Object& o, const TypeRules& rules, Fixed x, Fixed y) {
  // Use descriptor bounds for buildings and the common hit rectangle for units.
  const Fixed y0 = o.cur_y - to_fixed(o.render_height);
  const auto& bounds = rules.combat_bounds;
  return x >= o.cur_x + to_fixed(bounds[0]) && x < o.cur_x + to_fixed(bounds[2]) &&
         y >= y0 + to_fixed(bounds[1]) && y < y0 + to_fixed(bounds[3]);
}

bool in_sector(const Object& source, const Object& target, int angle, int width) {
  if (d2(source, target) > 96 * 96) return false;
  const int bearing = (256 - path::angle_of(target.cur_x - source.cur_x, target.cur_y - source.cur_y)) & 255;
  const int difference = ((bearing - angle + 128) & 255) - 128;
  return difference >= -width / 2 && difference <= width / 2;
}

bool weapon_allied(const World& w, int a, int b) {
  return a == b || (a >= 0 && a < 8 && b >= 0 && b < 8 && w.relation[a][b] == kFriend);
}
}  // namespace

GameSim::GameSim(std::shared_ptr<const RulesData> rules, Modifications modifications)
    : rules_(std::move(rules)), modifications_(modifications), initial_modifications_(modifications) {}

void GameSim::footprint(const TypeRules& r, int tx, int ty, int& x0, int& y0, int& x1, int& y1) {
  if (r.has_footprint_mask) {
    x0 = tx + 3; y0 = ty + 3; x1 = tx - 3; y1 = ty - 3;
    for (int i = 0; i < 49; ++i) if (r.footprint_mask[i] == 2) {
      x0 = std::min(x0, tx + i % 7 - 3); x1 = std::max(x1, tx + i % 7 - 3);
      y0 = std::min(y0, ty + i / 7 - 3); y1 = std::max(y1, ty + i / 7 - 3);
    }
    return;
  }
  x0 = tx - (r.foot_w - 1) / 2; x1 = x0 + r.foot_w - 1;
  y0 = ty - (r.foot_h - 1) / 2; y1 = y0 + r.foot_h - 1;
}

bool GameSim::occupies(const TypeRules& r, int tx, int ty, int x, int y) {
  if (r.has_footprint_mask) {
    int dx = x - tx + 3, dy = y - ty + 3;
    return dx >= 0 && dy >= 0 && dx < 7 && dy < 7 && r.footprint_mask[dy * 7 + dx] == 2;
  }
  int x0, y0, x1, y1; footprint(r, tx, ty, x0, y0, x1, y1);
  return x >= x0 && x <= x1 && y >= y0 && y <= y1;
}

void GameSim::block_footprint(const TypeRules& r, int tx, int ty, int delta) {
  int x0, y0, x1, y1; footprint(r, tx, ty, x0, y0, x1, y1);
  for (int y = std::max(0, y0); y <= std::min(nav_.height() - 1, y1); ++y)
    for (int x = std::max(0, x0); x <= std::min(nav_.width() - 1, x1); ++x)
      if (occupies(r, tx, ty, x, y)) nav_.add_block(x, y, 1, 1, delta);
}

void GameSim::attach_agent(Object& o) {
  if (o.idle_anchor_x < 0 || o.idle_anchor_y < 0) {
    o.idle_anchor_x = px(o.cur_x); o.idle_anchor_y = px(o.cur_y);
  }
  const TypeRules& r = rules_->type(o.type);
  if (is_ferry(o) || o.source == ObjectSource::Johnka || !r.mobile || r.flier || !mover_) { o.mover = -1; return; }
  o.mover = int32_t(mover_->add_agent({o.cur_x, o.cur_y}, r.radius_px * 256, std::max(256, r.speed),
                                      is_transport(o.type) ? path::MoveClass::Water : r.large ? path::MoveClass::Large : path::MoveClass::Small, o.side));
}

void GameSim::init(World& w) {
  w.visibility_rules = rules_;
  w.building_memory.clear();
  modifications_ = initial_modifications_;
  tick_ = w.original_save ? w.tick : 0;
  w.tick = tick_;
  w.unit_tactics.clear(); w.next_unit_tactic = 1;
  pending_.clear();
  log_.clear();
  next_trace_id_ = 0;
  object_order_ = {};
  for (size_t i = 0; i < w.objects.size(); ++i)
    if (!w.objects[i].removed || w.objects[i].alive) object_order_.insert(uint32_t(i + 1));
  if (!w.original_save) w.day_clock = std::clamp(w.mission.start_time, 0, kDayTicks - 1);
  w.ai_towns.assign(w.mission.towns.size(), {});
  w.town_speed.assign(w.mission.towns.size(), 1);
  w.repair_credits.assign(w.mission.towns.size(), 0);
  w.effects.clear();
  w.script_cameras.clear();
  w.messages.clear();
  w.message_retirement = 0;
  // V: mission visibility is combined with startup daylight before the first
  // acquisition pass (0x430ae0). Do not stamp object sight until the tick ends.
  if (!w.original_save && rules_->sight() && !w.visibility_brightness &&
      w.terrain.w > 0 && w.terrain.h > 0) {
    const int width = w.terrain.w + 1, height = w.terrain.h + 2;
    const int ambient = rules_->sight()->daylight[w.mission.tileset != 0][w.day_clock];
    w.visibility.sides.resize(std::max({w.visibility.sides.size(), w.side_state.size(), size_t(8)}));
    for (auto& layer : w.visibility.sides) {
      VisFile::Layer raw{width, height, std::vector<uint8_t>(size_t(width) * height, 0)};
      if (layer.w == w.terrain.w && layer.h == w.terrain.h &&
          layer.v.size() == size_t(layer.w) * layer.h) {
        for (int y = 0; y < layer.h; ++y) {
          for (int x = 0; x < layer.w; ++x)
            raw.v[size_t(y) * width + x] = uint8_t(std::max(0, ambient - layer.v[size_t(y) * layer.w + x]));
          raw.v[size_t(y) * width + layer.w] = raw.v[size_t(y) * width + layer.w - 1];
        }
        std::copy_n(raw.v.begin() + size_t(layer.h - 1) * width, width,
                    raw.v.begin() + size_t(layer.h) * width);
      }
      layer = std::move(raw);
    }
    w.visibility_brightness = true;
    ++w.fog_version;
  }
  // Reference computer intelligence starts with visibility value 24 (rules_ai.md).
  // Imported saves retain their recorded fog instead of restarting intelligence.
  if (!w.original_save) {
    for (const auto& side : w.mission.sides)
      if (side.only_comp && side.index >= 0 && side.index < int(w.visibility.sides.size()))
        std::fill(w.visibility.sides[side.index].v.begin(), w.visibility.sides[side.index].v.end(), uint8_t(24));
  }
  w.town_state.clear();
  for (const TownDef& t : w.mission.towns) {
    TownState state;
    state.index = t.index; state.side = t.side;
    for (const Object& o : w.objects)
      if (o.town_hall && o.town == t.index && o.side == t.side) { state.hall = o.id; break; }
    w.town_state.push_back(state);
  }
  for (SideState& s : w.side_state) { s.selected_tactic = -1; s.selected_ids.clear(); }
  nav_ = path::NavGrid();
  route_cache_.clear();
  if (w.passability.w == w.terrain.w && w.passability.h == w.terrain.h && !w.passability.v.empty())
    nav_.load_dat(w.passability.w, w.passability.h, w.passability.v.data());
  else
    nav_.reset(w.terrain.w, w.terrain.h);
  mover_ = std::make_unique<path::MoveSystem>(nav_);
  mover_->set_unit_unstick(modifications_.unit_unstick);
  if (w.side_state.size() < 8) w.side_state.resize(8);
  paused_ = false;
  spawn_counter_ = 0;
  std::fill(std::begin(income_total_), std::end(income_total_), 0);
  random_ = 0;
  sound_loops_.clear();
  w.sound_choices.clear();
  w.combat_sounds.clear();
  w.simulation_sounds = rules_->audio() != nullptr;
  if (script_.loaded() && !w.original_save) script_.init(w);
  for (Object& o : w.objects) {
    if (o.source == ObjectSource::Submarine && !o.removed && !w.original_save) {
      decoration(w, 27, 0, o.cur_x, o.cur_y, 0, o.side, o.id);
      w.effects.back().loop = true;
    }
    if (o.type < 0 || o.type >= kNumTypes) { o.type = -1; o.alive = true; continue; }   // unknown types become inert markers
    const TypeRules& r = rules_->type(o.type);
    o.initialize_health(r, bool(w.original_save));
    if (!w.original_save) {
      if (r.kind == 5 && r.cruise_height > 0 && o.render_height == 0) o.render_height = 30;
      if (r.flier) o.air_speed_px = o.air_min_speed_px = 0;
      if (r.kind == 5 && r.cruise_height > 0) {
        o.air_min_speed_px = 6 + int((next_rand() % 32768) * 6 / 32767);
        o.air_speed_px = o.air_min_speed_px;
      }
      o.progress = 1000;
      o.gold_harvest = {}; o.repair_harvest = {}; o.harvest_ready = false;
      if (r.structure) { initialize_gold(w, o); initialize_repair(w, o); }
      o.body_angle = o.facing * 32; o.turret_angle = o.body_angle;
      if (r.kind == 7 && o.alive && !o.removed) o.turret_angle = int(next_rand() & 255);
      o.turret_reload_tick = -1; o.tower_damage_level = o.tower_spark_ticks = 0;
      o.tower_damage_sound = 0;
      if (o.source == ObjectSource::Johnka) {
        o.removed = !o.vessel_enabled;
        o.vessel_route = o.vessel_enabled;
        o.transport_phase = 1;
      }
    }
    if (o.removed || !o.alive) continue;
    if (is_ferry(o)) {
      if (o.ferry_group_side < 0) o.ferry_group_side = o.side;
      continue;
    }
    attach_agent(o);
    if (o.mover < 0) mover_->block_formation_tile({px(o.cur_x) / kTilePx, px(o.cur_y) / kTilePx});
    if (r.structure) {
      block_footprint(r, px(o.cur_x) / kTilePx, px(o.cur_y) / kTilePx, +1);
    }
  }
  if (!w.original_save) {
    // Placement ids include submarine controllers and each vessel's passengers.
    // Keep the source group, including teams without a script ScenarioID.
    struct StartupGroup { path::Cell anchor; std::vector<uint32_t> agents; int64_t identity = 0; };
    std::map<std::pair<int, int>, StartupGroup> groups;
    uint32_t id = 0;
    for (const PlacedObject& p : w.mission.objects) {
      const auto placed_id = id + 1;
      id += uint32_t(1 + p.passengers.size());
      Object* o = w.find_mut(placed_id);
      if (!o || o->type != p.type || o->side != p.side ||
          !o->alive || o->removed || p.defence ||
          (p.source != ObjectSource::Team && p.source != ObjectSource::Town)) continue;
      auto key = std::make_pair(int(p.source), p.group);
      auto [it, inserted] = groups.try_emplace(key, StartupGroup{{p.x, p.y}, {}});
      if (inserted && p.source == ObjectSource::Town) {
        for (const auto& town : w.mission.towns)
          if (town.index == p.group) it->second.anchor = {town.x, town.y};
      }
      if (inserted) it->second.identity = -(int64_t(1) << 40) - int64_t(w.next_unit_tactic++);
      if (o->tactic == -1) {
        // Stable private identity, separate from selectable script tactic numbers.
        o->transient_tactic = it->second.identity;
      }
      if (o->mover >= 0) it->second.agents.push_back(uint32_t(o->mover));
    }
    for (auto& [key, group] : groups) {
      (void)key;
      mover_->order_formation(group.agents.data(), int(group.agents.size()), group.anchor);
    }
  }
  update_building_memory(w);
  refresh_tactics(w);
}

int GameSim::town_index(const World& w, int side) const {
  for (size_t i = 0; i < w.mission.towns.size(); i++)
    if (w.mission.towns[i].side == side) return int(i);
  return -1;
}

int GameSim::producing_town(const World& w, int side, const std::vector<uint32_t>& ids) const {
  if (ids.empty()) return town_index(w, side);
  const Object* o = w.find(ids.front());
  if (!o || !o->alive || o->removed || o->side != side) return -1;
  for (size_t i = 0; i < w.mission.towns.size(); ++i)
    if (w.mission.towns[i].side == side && w.mission.towns[i].index == o->town) return int(i);
  return -1;
}

const Object* GameSim::town_hall(const World& w, int town) const {
  if (town < 0 || town >= int(w.mission.towns.size())) return nullptr;
  const TownDef& t = w.mission.towns[size_t(town)];
  const int hall_type = rules_->town_building(t.type, t.race);
  for (const Object& o : w.objects)
    if (o.alive && !o.removed && o.side == t.side && o.town == t.index &&
        (o.town_hall || o.type == hall_type)) return &o;
  return nullptr;
}

int GameSim::upgrade_level(int race, int type) const {
  for (int level = 1; level <= 3; ++level)
    if (rules_->town_building(level, race) == type) return level;
  return -1;
}

bool GameSim::automatic_site(const World& w, int side, int type, int tx, int ty, int town, const Object* hall) const {
  if (hall) {
    const auto cells = placement_cells_at_hall(w, side, type, tx, ty, town, nullptr, hall);
    if (cells.empty() || std::any_of(cells.begin(), cells.end(), [](const auto& cell) { return cell.blocked; })) return false;
  } else if (!can_place(w, side, type, tx, ty, nullptr, nullptr, town)) return false;
  const auto& candidate = rules_->type(type);
  int x0, y0, x1, y1; footprint(candidate, tx, ty, x0, y0, x1, y1);
  // Automatic towns need walkable gaps between structures. Exact mask overlap
  // alone can pack irregular buildings into a ring that seals the producer.
  // This is an engine planner policy, independent of manual placement rules.
  for (const auto& object : w.objects) {
    if (!object.alive || object.removed || !rules_->type(object.type).structure) continue;
    const auto& other = rules_->type(object.type);
    const int ox = px(object.cur_x) / kTilePx, oy = px(object.cur_y) / kTilePx;
    int ox0, oy0, ox1, oy1; footprint(other, ox, oy, ox0, oy0, ox1, oy1);
    if (x1 + 1 < ox0 || ox1 + 1 < x0 || y1 + 1 < oy0 || oy1 + 1 < y0) continue;
    for (int y = y0; y <= y1; ++y) for (int x = x0; x <= x1; ++x) {
      if (!occupies(candidate, tx, ty, x, y)) continue;
      for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx)
        if (occupies(other, ox, oy, x + dx, y + dy)) return false;
    }
  }
  return true;
}

// Automatic placement is an engine policy pending reference placement evidence.
// Search nearest square rings, with stable row/column tie breaking.
bool GameSim::start_structure(World& w, int side, QueueItem& item) {
  const Object* hall = town_hall(w, item.town);
  if (!hall || hall->side != side || hall->progress < 1000) return false;
  TownDef& town = w.mission.towns[size_t(item.town)];
  const TypeRules& r = rules_->type(item.type);
  int tx = px(hall->cur_x) / kTilePx, ty = px(hall->cur_y) / kTilePx;
  int level = upgrade_level(town.race, item.type);
  if (level >= 0) {
    Object* o = w.find_mut(hall->id);
    const TypeRules& old = rules_->type(o->type);
    block_footprint(old, tx, ty, -1);
    if (!can_place(w, side, item.type, tx, ty, nullptr, nullptr, item.town)) {
      block_footprint(old, tx, ty, +1);
      return false;
    }
    item.previous_type = o->type;
    o->type = item.type; o->town_hall = true;
    o->hp_max = r.hp_max; o->hp = 0; o->secondary_hp = r.secondary_hp;
    o->harvest_ready = false; o->gold_harvest = {}; o->repair_harvest = {};
    initialize_repair(w, *o, item.created_clock);
    o->progress = 0; o->build_elapsed = 0;
    o->anim_state = kAnimConstruct; o->anim_tick = 0; o->body_tick = -1;
    item.object = o->id;
    block_footprint(r, tx, ty, +1);
    return true;
  }
  auto place = [&](int x, int y) {
    if (!automatic_site(w, side, item.type, x, y, item.town, hall)) return false;
    uint32_t id = spawn(w, item.type, side, x * kTilePx + kTilePx / 2, y * kTilePx + kTilePx / 2, 0, true);
    item.object = id;
    initialize_repair(w, *w.find_mut(id), item.created_clock);
    w.find_mut(id)->town = town.index;
    w.find_mut(id)->tactic = town.scenario_id;
    return true;
  };
  // Every occupied body cell must be within seven tiles of the hall on each
  // axis. Supported footprints extend at most four tiles from their centre;
  // a centre twelve or more tiles away therefore cannot produce a valid site.
  const int limit = std::min(12, std::max(w.terrain.w, w.terrain.h));
  for (int radius = 0; radius < limit; ++radius)
    for (int y = std::max(0, ty - radius); y <= std::min(w.terrain.h - 1, ty + radius); ++y) {
      if (y == ty - radius || y == ty + radius) {
        for (int x = std::max(0, tx - radius); x <= std::min(w.terrain.w - 1, tx + radius); ++x)
          if (place(x, y)) return true;
      } else {
        if (tx - radius >= 0 && place(tx - radius, y)) return true;
        if (tx + radius < w.terrain.w && place(tx + radius, y)) return true;
      }
    }
  return false;
}

uint32_t GameSim::spawn(World& w, int type, int side, int pxx, int pyy, int hp, bool constructing) {
  Object o;
  o.id = uint32_t(w.objects.size() + 1);
  o.type = type;
  o.side = side;
  o.source = ObjectSource::Team;
  o.facing = 6;
  o.body_angle = o.turret_angle = o.facing * 32;
  const TypeRules& r = rules_->type(type);
  o.hp = hp;
  o.initialize_health(r);
  if (r.kind == 7 && !constructing) o.turret_angle = int(next_rand() & 255);
  if (r.kind == 5 && r.cruise_height > 0) o.render_height = 30;
  if (r.kind == 5 && r.cruise_height > 0) {
    o.air_min_speed_px = 6 + int((next_rand() % 32768) * 6 / 32767);
    o.air_speed_px = o.air_min_speed_px;
  }
  o.anim_variant = o.id * 2654435761u >> 8; // Stable presentation fallback, as for mission placements.
  o.teleport(to_fixed(pxx), to_fixed(pyy));
  if (constructing) {
    o.progress = 0; o.build_elapsed = 0; o.build_total = std::max(1, r.time);
    o.hp = 1;
    o.anim_state = kAnimConstruct;
    o.construction_overlay = r.kind == 7;
  }
  if (r.structure) {
    initialize_repair(w, o);
    if (!constructing) initialize_gold(w, o);
  }
  w.objects.push_back(o);
  object_order_.insert(o.id);
  Object& ref = w.objects.back();
  attach_agent(ref);
  if (r.structure) {
    block_footprint(r, pxx / kTilePx, pyy / kTilePx, +1);
  }
  return ref.id;
}

void GameSim::kill(World& w, Object& o) {
  if (!o.alive) return;
  const auto passengers = o.cargo;
  o.cargo.clear();
  for (auto id : passengers) if (auto* passenger = w.find_mut(id)) {
    passenger->carrier = 0; kill(w, *passenger); retire(w, *passenger);
  }
  o.alive = false;
  if (is_ferry(o)) { o.boat_state = 0; o.vessel_route = false; }
  o.hp = 0;
  o.order = uint8_t(Order::Idle);
  o.target = 0;
  o.release_target = 0;
  o.attack_facing = 0;
  o.corpse_ticks = 0;
  const TypeRules& r = rules_->type(o.type);
  if (r.kind == 0) {
    o.anim_variant = next_rand() % 3;
    if (o.type == 82) {
      combat_sound(w, 150, o, -400);
      decoration(w, data::kMarineDeathExplosionAnim, int(next_rand() % 3),
                 o.cur_x, o.cur_y + to_fixed(1), 1, o.side, o.id);
    }
  }
  if (r.kind == 1 || r.kind == 3 || r.kind == 4 || r.kind == 5 || r.kind == 6 || r.kind == 9) {
    decoration(w, data::kVehicleExplosionAnim, int(next_rand() % 3), o.cur_x, o.cur_y, o.render_height, o.side);
    if (!r.flier) decoration(w, data::kVehicleDebrisAnim, int(next_rand() % 20), o.cur_x, o.cur_y, -1, o.side);
    retire(w, o);
  }
  if (r.structure) {
    // Known-radius rubble is drawn by the object provider; retain the provisional
    // small-rubble effect only when its radius is unavailable.
    if (o.destruction_radius < 0 && o.progress >= 1000)
      decoration(w, 116, int(next_rand() % 20), o.cur_x, o.cur_y, -1, o.side);
    block_footprint(r, px(o.cur_x) / kTilePx, px(o.cur_y) / kTilePx, -1);
    // Keep known rubble visible for its resource lifetime; unknown radii and
    // construction cancellations remain explicit missing visual inputs.
    if (o.destruction_radius < 0 || o.progress < 1000) { retire(w, o); return; }
  }
  o.anim_state = kAnimDie;
  o.anim_tick = 0;
  if (o.mover >= 0) {
    mover_->stop(uint32_t(o.mover));
    path::Agent& a = mover_->agents_mut()[size_t(o.mover)];
    if (is_transport(o.type)) a.enabled = false;
    a.radius = 0;   // corpses do not block
    a.hold = true;
  }
}

const Object* GameSim::nearest_enemy(const World& w, const Object& o, bool fire_only) const {
  const auto& source = rules_->type(o.type);
  const bool tower = source.kind == 7;
  const auto own = w.unit_tactics.find(tactic_key(o));
  if (own == w.unit_tactics.end()) return nullptr;
  const auto& tactic = own->second;
  if (fire_only && tactic.moving() && (o.attack_mode == AttackMode::Direct || o.attack_mode == AttackMode::Defensive)) return nullptr;
  const Object* best = nullptr;
  int64_t distance = std::numeric_limits<int64_t>::max();
  // G: nearest eligible member with lower-id ties substitutes for assignment scores.
  // Mobile discovery belongs to the tactic. Towers use their ready/early-reload
  // assignment window and can acquire an enemy entering weapon range immediately.
  for (const auto& t : w.objects) {
    if (t.removed || !t.alive || t.type < 0 || t.carrier || t.type == 84 || t.progress < 1000 || !damageable(t) ||
        ferry_protected(t) || weapon_allied(w, o.side, t.side) || !object_visible(w, o.side, t)) continue;
    if (!tower) {
      // V: normal tactic assignment excludes ordinary buildings. In particular,
      // an indestructible hall must not interrupt an approach for town capture.
      // Explicit focus orders and Defence acquisition use separate paths.
      if (rules_->type(t.type).kind == 2) continue;
      const auto enemy_key = tactic_key(t);
      if (std::find(tactic.enemies.begin(), tactic.enemies.end(), enemy_key) == tactic.enemies.end()) continue;
      auto enemy = w.unit_tactics.find(enemy_key);
      if (enemy == w.unit_tactics.end() || tactic_norm(enemy->second.x - tactic.x, enemy->second.y - tactic.y) >= 25) continue;
    }
    if (rules_->type(o.type).kind == 0 && pursuit_distance(o, t) > 1152) continue;
    const auto shot = rules_->attack(o.type, t.type, weapon_allied(w, o.side, t.side));
    if (!shot.damage_known || !shot.getters_known || shot.damage <= 0) continue;
    if (source.flier && tactic_norm(px(t.cur_x) / kTilePx - tactic.x, px(t.cur_y) / kTilePx - tactic.y) > tactic_reach(o.attack_mode)) continue;
    if (fire_only || o.attack_mode == AttackMode::Direct || source.kind == 7) {
      const auto reach = weapon_reach(source, rules_->type(t.type), shot);
      if (!weapon_in_range(source, int64_t(px(t.cur_x)) - px(o.cur_x),
                           int64_t(px(t.cur_y)) - px(o.cur_y), reach)) continue;
    }
    if (o.mover >= 0 && !source.flier && !fire_only) {
      // G: retain the engine's disconnected-water guard until reference member
      // path failure/retaliation arbitration is established.
      const auto& agent = mover_->agents()[size_t(o.mover)];
      const auto reach = weapon_reach(source, rules_->type(t.type), shot);
      bool reachable = weapon_in_range(source, px(t.cur_x) - px(o.cur_x), px(t.cur_y) - px(o.cur_y), reach);
      for (int y = std::max(0, int((px(t.cur_y) - reach) / kTilePx)); !reachable && y <= std::min(nav_.height() - 1, int((px(t.cur_y) + reach) / kTilePx)); ++y)
        for (int x = std::max(0, int((px(t.cur_x) - reach) / kTilePx)); x <= std::min(nav_.width() - 1, int((px(t.cur_x) + reach) / kTilePx)); ++x) {
          const path::Vec2 candidate{tile_center_fixed(x), tile_center_fixed(y)};
          if (weapon_in_range(source, px(candidate.x) - px(t.cur_x), px(candidate.y) - px(t.cur_y), reach) &&
              nav_.connected(px(o.cur_x) / kTilePx, px(o.cur_y) / kTilePx, x, y, agent.cls) &&
              !nav_.disc_hits(candidate, agent.radius, agent.cls)) { reachable = true; break; }
        }
      if (!reachable) continue;
    }
    // V: Local_assign keeps the chase assignment when it is fireable.
    if (fire_only && !tower && t.id == o.target) return &t;
    const auto d = d2(o, t);
    if (d < distance || (d == distance && best && t.id < best->id)) { best = &t; distance = d; }
  }
  return best;
}

// ---- commands ----------------------------------------------------------------------------------------------------

void GameSim::apply(World& w, const Command& c) {
  SideState* ss = c.side < w.side_state.size() ? &w.side_state[c.side] : nullptr;
  const auto& command_ids = c.ids.empty() && ss ? ss->selected_ids : c.ids;
  auto own_ids = [&](bool need_mobile) {
    std::vector<Object*> v;
    for (uint32_t id : command_ids) {
      Object* o = w.find_mut(id);
      if (!o || o->removed || !o->alive || o->side != c.side || o->type < 0 || is_ferry(*o) || (is_transport(o->type) && !o->vessel_enabled)) continue;
      const TypeRules& r = rules_->type(o->type);
      if (need_mobile && !(r.mobile || r.flier)) continue;
      if (std::find(v.begin(), v.end(), o) == v.end()) v.push_back(o);
    }
    return v;
  };
  auto select = [&](std::vector<uint32_t> ids) {
    ss->selected_ids = std::move(ids);
    ss->selected_tactic = -1;
    if (!ss->selected_ids.empty()) {
      int tactic = w.find(ss->selected_ids.front())->tactic;
      if (tactic >= 0 && std::all_of(ss->selected_ids.begin(), ss->selected_ids.end(),
          [&](uint32_t id) { return w.find(id)->tactic == tactic; })) ss->selected_tactic = tactic;
    }
    if (w.local_side == c.side) w.selection.ids = ss->selected_ids;
  };
  switch (c.type) {
    case Pct::PauseOn: paused_ = true; break;
    case Pct::PauseOff: paused_ = false; break;
    case Pct::Board: {
      auto* ferry = w.find_mut(uint32_t(c.a));
      if (ferry && is_ferry(*ferry)) ferry_follow(w, command_ids, c.side, *ferry);
      break;
    }
    case Pct::Unload: break; // Retired player transport command; shuttles unload themselves.
    case Pct::Move:
    case Pct::AttackMove: {
      std::vector<Object*> v = own_ids(true);
      std::vector<uint32_t> members;
      // Coordinates come from untrusted command packets: clamp into the map before any fixed-point conversion.
      const int cx = std::clamp(c.a, 0, std::max(0, w.width_px() - 1)), cy = std::clamp(c.b, 0, std::max(0, w.height_px() - 1));
      for (Object* o : v) {
        o->boarding = 0; o->vessel_route = false;
        o->order = uint8_t(c.type == Pct::Move ? Order::Move : Order::AttackMove);
        o->dest_x = cx; o->dest_y = cy; o->target = 0; o->resume = 0;
        o->follow_tactic = -1;
        members.push_back(o->id);
      }
      move_tactic(w, members, cx, cy);
      break;
    }
    case Pct::Attack: {
      const Object* t = w.find(uint32_t(c.a));
      if (t && is_ferry(*t)) {
        ferry_follow(w, command_ids, c.side, *w.find_mut(t->id));
        break;
      }
      if (!t || t->removed || !t->alive || !damageable(*t) || ferry_protected(*t) ||
          (w.visibility_brightness && !object_visible(w, c.side, *t))) break;
      for (Object* o : own_ids(true)) {
        if (o->id == t->id || !rules_->type(o->type).armed) continue;
        o->boarding = 0;
        if (auto it = w.unit_tactics.find(tactic_key(*o)); it != w.unit_tactics.end()) {
          it->second.state = GroupState::Stopped; it->second.merging = false; it->second.lost = false;
          it->second.path.clear(); it->second.enemies.clear();
        }
        o->return_to_tactic = false;
        o->order = uint8_t(Order::Attack); o->target = t->id; o->resume = 0; o->idle_attack = false;
        o->follow_tactic = -1;
        if (o->attack_mode == AttackMode::Direct && o->mover >= 0) mover_->stop(uint32_t(o->mover));
      }
      break;
    }
    case Pct::AttackMode: {
      if (!ss || c.a < 0 || c.a > 3) break;
      const auto members = own_ids(true);
      std::vector<TacticKey> tactics;
      for (const Object* o : members) tactics.push_back(tactic_key(*o));
      for (size_t i = 0; i < tactics.size(); ++i)
        for (const auto& [key, team] : w.unit_tactics)
          if (team.lost && team.merging && team.parent == tactics[i] &&
              std::find(tactics.begin(), tactics.end(), key) == tactics.end()) tactics.push_back(key);
      for (Object& o : w.objects) {
        if (o.removed || !o.alive || o.side != c.side || o.type < 0) continue;
        const auto& r = rules_->type(o.type);
        if (!(r.mobile || r.flier)) continue;
        const bool selected = std::find(command_ids.begin(), command_ids.end(), o.id) != command_ids.end();
        const bool attached = std::find(tactics.begin(), tactics.end(), tactic_key(o)) != tactics.end();
        if (!selected && !attached) continue;
        o.attack_mode = AttackMode(c.a);
        if (auto it = w.unit_tactics.find(tactic_key(o)); it != w.unit_tactics.end()) it->second.enemies.clear();
        // Clear combat assignment on a mode change; preserve the movement destination.
        if (o.order == uint8_t(Order::Attack)) {
          o.idle_attack = false;
          finish_attack(o);
        }
      }
      break;
    }
    case Pct::Stop:
      for (Object* o : own_ids(true)) script_stop(w, {o->id});
      break;
    case Pct::Garrison:
    case Pct::RepairMode:
    case Pct::DestroyHere: {
      if (!ss) break;
      auto ti = std::find_if(w.town_state.begin(), w.town_state.end(), [&](const TownState& t) {
        return t.index == c.b && t.side == c.side;
      });
      if (ti == w.town_state.end()) break;
      TownState& town = *ti;
      const Object* hall = w.find(town.hall);
      if (!hall || !hall->alive || hall->removed || hall->side != c.side) break;
      if (c.type == Pct::RepairMode) {
        if (c.a < 0 || c.a > 2) break;
        const auto mode = RepairMode(c.a);
        if (town.repair_mode != mode) { town.marked.clear(); town.repair_mode = mode; }
      } else if (c.type == Pct::DestroyHere) {
        if (town.repair_mode == RepairMode::Off) break;
        // A duplicated id in one packet is one toggle, just like a selection set.
        std::vector<uint32_t> seen;
        for (Object* o : own_ids(false)) {
          if (std::find(seen.begin(), seen.end(), o->id) != seen.end()) continue;
          seen.push_back(o->id);
          auto mark = std::find(town.marked.begin(), town.marked.end(), o->id);
          if (mark != town.marked.end()) town.marked.erase(mark);
          else if (mark_eligible(*o, town)) town.marked.push_back(o->id);
        }
      } else {
        // Allocate independently of object iteration order and avoid existing script tactic ids.
        int32_t tactic = 0;
        for (const Object& o : w.objects) {
          const int reserved = std::max(o.tactic, o.ferry_destination);
          if (reserved == std::numeric_limits<int32_t>::max()) { tactic = -1; break; }
          tactic = std::max(tactic, reserved + 1);
        }
        if (tactic < 0) break;
        std::vector<uint32_t> extracted;
        for (Object& o : w.objects) {
          const TypeRules& r = rules_->type(o.type);
          if (o.town != town.index || o.side != c.side || !o.alive || o.removed || o.hp <= 0 ||
              r.structure || !(r.mobile || r.flier)) continue;
          o.town = -1; o.tactic = tactic;
          extracted.push_back(o.id);
        }
        if (!extracted.empty()) {
          ss->selected_tactic = tactic;
          ss->selected_ids = extracted;
          if (w.local_side == c.side) w.selection.ids = std::move(extracted);
        }
      }
      break;
    }
    case Pct::SelectGroup: {
      if (!ss || c.a < 0 || c.a >= 10 || c.b != 0) break;
      std::vector<uint32_t> ids;
      for (uint32_t id : ss->groups[c.a]) {
        const Object* o = w.find(id);
        if (o && o->alive && !o->removed && o->type >= 0 && !is_ferry(*o) && o->side == c.side) ids.push_back(id);
      }
      select(std::move(ids));
      break;
    }
    case Pct::SelectByNo: {
      if (!ss || c.a < 0 || c.b != 0) break;
      std::vector<uint32_t> ids;
      for (const Object& o : w.objects)
        if (o.alive && !o.removed && o.type >= 0 && !is_ferry(o) && o.side == c.side && o.tactic == c.a) ids.push_back(o.id);
      if (!ids.empty()) select(std::move(ids));
      break;
    }
    case Pct::FollowTeam: {
      if (!ss || c.a < 0 || c.b != 0) break;
      auto mobile = [&](const Object& o) {
        return o.alive && !o.removed && o.type >= 0 && o.side == c.side &&
            (rules_->type(o.type).mobile || rules_->type(o.type).flier);
      };
      if (std::none_of(w.objects.begin(), w.objects.end(), [&](const Object& o) {
            return mobile(o) && o.tactic == c.a;
          })) break;
      std::vector<int> sources;
      for (const Object* o : own_ids(true))
        if (o->tactic >= 0 && std::find(sources.begin(), sources.end(), o->tactic) == sources.end()) sources.push_back(o->tactic);
      // Reject the entire order if any leader path reaches a source tactic.
      std::vector<int> reachable{c.a};
      for (size_t i = 0; i < reachable.size(); ++i)
        for (const Object& o : w.objects)
          if (mobile(o) && o.tactic == reachable[i] && o.follow_tactic >= 0 &&
              std::find(reachable.begin(), reachable.end(), o.follow_tactic) == reachable.end()) reachable.push_back(o.follow_tactic);
      if (std::any_of(sources.begin(), sources.end(), [&](int t) {
            return std::find(reachable.begin(), reachable.end(), t) != reachable.end();
          })) break;
      for (Object& o : w.objects) {
        if (!mobile(o) || std::find(sources.begin(), sources.end(), o.tactic) == sources.end()) continue;
        o.follow_tactic = c.a; o.order = uint8_t(Order::Follow); o.target = 0; o.resume = 0;
        o.dest_x = o.dest_y = -1;
        if (o.mover >= 0) mover_->stop(uint32_t(o.mover));
      }
      break;
    }
    case Pct::CreateGroup:
    case Pct::AddToGroup:
      if (ss && c.a >= 0 && c.a < 10) {
        std::vector<uint32_t>& g = ss->groups[c.a];
        if (c.type == Pct::CreateGroup) g.clear();
        for (Object* o : own_ids(false))
          if (std::find(g.begin(), g.end(), o->id) == g.end()) g.push_back(o->id);
      }
      break;
    case Pct::SetModifications:
      if (c.a >= 0 && Modifications::valid(uint32_t(c.a))) {
        modifications_ = Modifications::from_bits(uint32_t(c.a));
        mover_->set_unit_unstick(modifications_.unit_unstick);
      }
      break;
    case Pct::PauseBuild: {
      if (!ss || c.a < 0 || c.a > 2 || c.b < 0) break;
      int town = producing_town(w, c.side, c.ids);
      for (size_t i = 0; i < ss->queue.size(); ++i) {
        auto& q = ss->queue[i];
        if (c.b > 0 && size_t(c.b - 1) != i) continue;
        if (q.town != town || !q.started) continue;
        if (c.a == 2) cancel_production(w, *ss, i);
        else q.paused = c.a == 1;
        break;
      }
      break;
    }
    case Pct::BuildMode: {
      int ti = producing_town(w, c.side, c.ids);
      if (ti >= 0 && ti < int(w.town_speed.size()) && c.a >= 0 && c.a <= 2) w.town_speed[ti] = c.a;
      break;
    }
    case Pct::QueueKill:
      if (ss && c.a >= 0 && c.a < int(ss->queue.size())) {
        cancel_production(w, *ss, size_t(c.a));
      }
      break;
    case Pct::PlaceBuilding:
    case Pct::Build: {
      if (!ss) break;
      int ti = producing_town(w, c.side, c.ids);
      if (ti < 0) break;
      const std::vector<MenuItem> items = menu(w, c.side, ti);
      const MenuItem* mi = nullptr;
      for (const MenuItem& m : items) if (m.type == c.a) mi = &m;
      if (!mi) break;
      const char* why = "";
      bool admitted = false;
      const auto& td = w.mission.towns[size_t(ti)];
      for (const auto& recipe : rules_->build_list(td.race, td.type))
        if (recipe.type == c.a) admitted = menu_ok(w, c.side, recipe, ti, &why, nullptr, true);
      if (!admitted) break;
      if (std::count_if(ss->queue.begin(), ss->queue.end(),
                        [ti](const QueueItem& q) { return q.town == ti && !q.started; }) >= kProductionQueueCapacity) break;
      const bool place = mi->construct || c.type == Pct::PlaceBuilding;
      if (c.type == Pct::PlaceBuilding && !mi->place) break;
      // Coordinates are bounded for engine storage; placement was checked by
      // the client. Packet admission neither retests the site nor charges cash.
      if (place && (c.b < 0 || c.c < 0 || c.b >= w.terrain.w || c.c >= w.terrain.h)) break;
      QueueItem q{c.a, std::max(1, mi->time), std::max(1, mi->time), ti, 0};
      q.created_clock = w.day_clock;
      if (place) {
        q.tile_x = c.b; q.tile_y = c.c;
        q.object = spawn(w, q.type, c.side, c.b * kTilePx + kTilePx / 2,
                         c.c * kTilePx + kTilePx / 2, 0, true);
        auto* object = w.find_mut(q.object);
        object->town = w.mission.towns[size_t(ti)].index;
        object->tactic = w.mission.towns[size_t(ti)].scenario_id;
        object->build_total = q.total;
      }
      ss->queue.push_back(q);
      if (rules_->type(q.type).kind == 2 && ti < int(w.ai_towns.size()))
        w.ai_towns[size_t(ti)].science_timer = -1;
      break;
    }
    default: break;
  }
}

bool GameSim::mark_eligible(const Object& o, const TownState& town) const {
  if (o.removed || !o.alive || o.hp <= 0 || o.side != town.side || o.town != town.index ||
      o.town_hall || o.id == town.hall || o.progress < 1000 || !rules_->type(o.type).structure) return false;
  return town.repair_mode == RepairMode::Destroy || o.hp < o.hp_max;
}

void GameSim::maintain_town_marks(World& w) {
  for (auto it = w.town_state.rbegin(); it != w.town_state.rend(); ++it) {
    TownState& town = *it;
    const Object* hall = w.find(town.hall);
    if (!hall || !hall->alive || hall->removed || hall->side != town.side) { town.marked.clear(); continue; }
    town.marked.erase(std::remove_if(town.marked.begin(), town.marked.end(), [&](uint32_t id) {
      const Object* o = w.find(id);
      return !o || !mark_eligible(*o, town);
    }), town.marked.end());
    if (town.repair_mode != RepairMode::Off) continue;
    for (const Object& o : w.objects)
      if (rules_->type(o.type).kind == 2 && mark_eligible(o, town) &&
          std::find(town.marked.begin(), town.marked.end(), o.id) == town.marked.end()) town.marked.push_back(o.id);
  }
}

// Credits are a per-tick work budget, independent of side cash. Groups are
// snapshotted before service so healing never changes priority within this tick.
void GameSim::service_towns(World& w) {
  for (size_t ti = w.town_state.size(); ti-- > 0;) {
    TownState& town = w.town_state[ti];
    int64_t budget = w.repair_credits[ti];
    w.repair_credits[ti] = 0;
    if (budget <= 0) continue;
    std::array<std::vector<uint32_t>, 4> groups;
    for (uint32_t id : town.marked) {
      const Object* o = w.find(id);
      if (!o || !mark_eligible(*o, town)) continue;
      int group = rules_->type(o->type).kind == 7 ? 3 :
                  o->hp_max / o->hp > 3 ? 0 : o->hp_max / o->hp > 2 ? 1 : 2;
      groups[size_t(group)].push_back(id);
    }
    const bool destroy = town.repair_mode == RepairMode::Destroy;
    const std::array<int, 4> order = destroy ? std::array<int, 4>{0, 1, 2, 3} : std::array<int, 4>{3, 0, 1, 2};
    for (int group : order) {
      const auto& ids = groups[size_t(group)];
      if (ids.empty() || budget == 0) continue;
      if (destroy) budget *= 3;
      const int64_t share = budget / int64_t(ids.size());
      for (uint32_t id : ids) {
        if (budget == 0) break;
        Object* o = w.find_mut(id);
        int64_t work = std::min({share, budget, int64_t(destroy ? o->hp : o->hp_max - o->hp)});
        if (work == 0) {
          town.marked.erase(std::remove(town.marked.begin(), town.marked.end(), id), town.marked.end());
          continue;
        }
        if (destroy) {
          // Weapon 10 supplies attribution; the service passes explicit damage,
          // rather than calculating another descriptor weapon hit.
          if (!rules_->type(o->type).service_damage_protected) {
            o->hp = int(std::max<int64_t>(std::numeric_limits<int>::min(), int64_t(o->hp) - work * 3));
            o->last_hit_by = ids.front();
            if (o->hp <= 0) kill(w, *o);
          }
        } else o->hp += int(work);
        budget -= work;
      }
      if (destroy) budget /= 3;
    }
  }
}

// Facility coverage is independent of the credit-funded repair/destroy queue.
void GameSim::service_facilities(World& w) {
  const auto count = std::count_if(w.objects.begin(), w.objects.end(), [](const auto& o) { return !o.removed; });
  const bool spatial = count > 256;
  for (size_t ti = 0; ti < w.mission.towns.size(); ++ti) {
    const auto* hall = town_hall(w, int(ti));
    if (!hall || hall->progress < 1000) continue;
    bool workshop = false, stable = false, air = false;
    for (const auto& o : w.objects) {
      if (!o.alive || o.removed || o.side != hall->side ||
          o.town != w.mission.towns[ti].index || o.progress < 1000) continue;
      workshop |= o.type == 20 || o.type == 51 || o.type == 74;
      stable |= o.type == 15 || o.type == 44 || o.type == 77;
      air |= o.type == 25 || o.type == 52 || o.type == 79;
    }
    // V: an air facility alone does not open the service path.
    if (!workshop && !stable) continue;
    for (auto& o : w.objects) {
      if (!o.alive || o.removed || o.type < 0 || o.side < 0 || o.side >= 8 ||
          (o.side != hall->side && w.relation[hall->side][o.side] != kFriend)) continue;
      const auto& r = rules_->type(o.type);
      const bool machine = r.kind == 1 || r.kind == 2 || r.kind == 4 || r.kind == 6 ||
                           r.kind == 7 || r.kind == 8 || r.kind == 9 || r.kind == 10;
      if (!(workshop && machine) && !(stable && r.kind == 0 && r.category_f4) &&
          !(spatial && air && r.flier)) continue;
      const int64_t dx = px(o.cur_x) - px(hall->cur_x), dy = px(o.cur_y) - px(hall->cur_y);
      if (spatial) {
        if (std::abs(dx) > 384 || std::abs(dy) > 384) continue;
      } else {
        const int64_t tx = px(o.cur_x) / kTilePx - px(hall->cur_x) / kTilePx;
        const int64_t ty = px(o.cur_y) / kTilePx - px(hall->cur_y) / kTilePx;
        if (tx * tx + ty * ty >= 65) continue;
      }
      if (r.kind == 2 || r.kind == 7 || r.kind == 6) {
        if (o.hp < o.hp_max) o.hp = int(std::min(int64_t(o.hp_max), int64_t(o.hp) + 10));
      } else o.regen_service_ticks = 10;
    }
  }
}

// ---- economy -----------------------------------------------------------------------------------------------------

// The first town-local structure prerequisite is the producer; side-wide
// prerequisites unlock technology. Units without one use the town hall.
int GameSim::training_producer(const World& w, int town, int type) const {
  const auto& td = w.mission.towns[size_t(town)];
  for (const auto& recipe : rules_->build_list(td.race, td.type)) if (recipe.type == type)
    for (const auto& need : recipe.prereq)
      if (!need.side_wide && rules_->type(need.type).structure) return need.type;
  return rules_->town_building(td.type, td.race);
}

int GameSim::training_capacity(const World& w, int town, int producer) const {
  if (modifications_.parallel_training != 0) return modifications_.parallel_training;
  const auto& td = w.mission.towns[size_t(town)];
  return int(std::count_if(w.objects.begin(), w.objects.end(), [&](const auto& o) {
    return o.alive && !o.removed && o.side == td.side && o.town == td.index &&
        o.type == producer && o.progress >= 1000;
  }));
}

bool GameSim::menu_ok(const World& w, int side, const BuildItem& it, int town, const char** why, const QueueItem* reservation, bool admission) const {
  const SideDef* sd = nullptr;
  for (const SideDef& s : w.mission.sides) if (s.index == side) sd = &s;
  if (sd && std::find(sd->disabled.begin(), sd->disabled.end(), it.type) != sd->disabled.end()) { *why = "disabled"; return false; }
  if (!admission) for (const Prerequisite& need : it.prereq) {
    bool have = false;
    for (const Object& o : w.objects)
      if (!o.removed && o.alive && o.side == side && o.type == need.type && o.progress >= 1000 && (need.side_wide || o.town == w.mission.towns[size_t(town)].index)) { have = true; break; }
    if (!have) { *why = "needs building"; return false; }
  }
  const TownDef& td = w.mission.towns[size_t(town)];
  const int level = upgrade_level(td.race, it.type);
  if (rules_->type(it.type).structure && !it.construct) {
    const Object* hall = town_hall(w, town);
    if (!hall || hall->progress < 1000) { *why = "needs town hall"; return false; }
    if (level >= 0) {
      if (level <= td.type) { *why = "already developed"; return false; }
      for (const auto& q : w.side_state[side].queue)
        if (&q != reservation && q.town == town && upgrade_level(td.race, q.type) >= 0) { *why = "upgrade queued"; return false; }
    }
  }
  // Only map-construction entries reserve a single structure of their type.
  // Queued farms, mines and defences remain repeatable; upgrades have their own guard above.
  bool repeat_producer = false;
  if (modifications_.parallel_training == 0 && it.construct)
    for (const auto& recipe : rules_->build_list(td.race, td.type))
      if (!rules_->type(recipe.type).structure && training_producer(w, town, recipe.type) == it.type)
        repeat_producer = true;
  if (it.construct && !repeat_producer) {
    for (const Object& o : w.objects)
      if ((!reservation || o.id != reservation->object) && !o.removed && o.alive && o.side == side && o.town == td.index && o.type == it.type) {
        *why = "already built"; return false;
      }
    for (const auto& q : w.side_state[side].queue)
      if (&q != reservation && q.town == town && q.type == it.type) { *why = "already queued"; return false; }
  }
  return true;
}

std::vector<MenuItem> GameSim::menu(const World& w, int side, int town) const {
  std::vector<MenuItem> out;
  int ti = town < 0 ? town_index(w, side) : town;
  if (side < 0 || side >= int(w.side_state.size()) || ti < 0 || ti >= int(w.mission.towns.size()) || w.mission.towns[ti].side != side) return out;
  const TownDef& t = w.mission.towns[size_t(ti)];
  for (const BuildItem& it : rules_->build_list(t.race, t.type)) {
    const TypeRules& r = rules_->type(it.type);
    MenuItem m;
    bool computer = false;
    for (const auto& sd : w.mission.sides) if (sd.index == side) computer = sd.only_comp;
    const bool hostile_all = w.enemy_all(side);
    int speed = ti < int(w.town_speed.size()) ? w.town_speed[ti] : 1;
    m.type = it.type; m.construct = it.construct;
    m.place = r.structure && upgrade_level(t.race, it.type) < 0;
    m.price = production_value(r.price, t.type, speed, computer, hostile_all, false);
    const int nominal = std::max(1, production_value(r.time, t.type, speed, computer, hostile_all, true));
    m.work_rate = r.hp_max / nominal;
    m.time = m.work_rate > 0 ? int((int64_t(r.hp_max) + m.work_rate - 1) / m.work_rate) : nominal;
    const char* why = "";
    m.enabled = menu_ok(w, side, it, ti, &why);
    m.why_not = why;
    out.push_back(m);
  }
  return out;
}

std::vector<PlacementCell> GameSim::placement_cells(const World& w, int side, int type, int tx, int ty,
    int town, const QueueItem* reservation) const {
  if (town < 0) town = town_index(w, side);
  return placement_cells_at_hall(w, side, type, tx, ty, town, reservation, town_hall(w, town));
}

std::vector<PlacementCell> GameSim::placement_cells_at_hall(const World& w, int side, int type, int tx, int ty,
    int town, const QueueItem* reservation, const Object* hall) const {
  const auto& r = rules_->type(type);
  if (!r.structure || !nav_.in_bounds(tx, ty)) return {{tx, ty, "outside map"}};
  const char* global = nullptr;
  if (!hall || hall->side != side || hall->progress < 1000) global = "needs town hall";
  const bool strict = !modifications_.relaxed_placement;
  const bool upgrade = hall && town >= 0 &&
      upgrade_level(w.mission.towns[size_t(town)].race, type) >= 0;
  const bool need_a = r.kind != 7 && !upgrade && r.harvest.rate_a != 0;
  const bool need_b = r.kind != 7 && !upgrade && r.harvest.rate_b != 0;
  int x0, y0, x1, y1; footprint(r, tx, ty, x0, y0, x1, y1);
  // Reject pathological fallback descriptors without allocating an unbounded preview.
  if (int64_t(x1) - x0 > 7 || int64_t(y1) - y0 > 7) return {{tx, ty, "invalid footprint"}};
  bool deposit = false;
  std::vector<PlacementCell> cells;
  if (x1 >= x0 && y1 >= y0) cells.reserve(size_t(x1 - x0 + 1) * size_t(y1 - y0 + 1));
  const auto* light = visibility_layer(w, side);
  for (int y = y0; y <= y1; ++y) for (int x = x0; x <= x1; ++x) {
    if (!occupies(r, tx, ty, x, y)) continue;
    const uint16_t resource = w.resources.in(x, y) ? w.resources.at(x, y) : 0;
    deposit |= (need_a && (resource & 255)) || (need_b && (resource >> 8));
    const char* reason = global;
    if (!nav_.in_bounds(x, y)) reason = "outside map";
    else if (!reason) {
      const int64_t dx = int64_t(x) - px(hall->cur_x) / kTilePx;
      const int64_t dy = int64_t(y) - px(hall->cur_y) / kTilePx;
      if (dx * dx + dy * dy >= 64) reason = "too far from town hall";
      else if (nav_.terrain(x, y) < 2) reason = "terrain blocked";
      else if ((!reservation || !reservation->object) &&
          nav_.blocked(x, y, path::MoveClass::Large)) reason = "occupied";
      // G: use the engine side brightness grid for side +0x690. Placement
      // reads the tile byte, unlike picking's interpolated brightness.
      else if (strict && light && (w.visibility_brightness ?
          light->v[size_t(y) * light->w + x] <= 32 :
          152 - std::min(152, int(light->v[size_t(y) * light->w + x])) <= 32))
        reason = "tile not lit";
      if (!reason) for (const auto& object : w.objects) {
        if (!object.alive || object.removed || object.type < 0 ||
            (reservation && object.id == reservation->object)) continue;
        const auto& other = rules_->type(object.type);
        if (other.structure) {
          if (&object == hall && upgrade) continue;
          const int ox = px(object.cur_x) / kTilePx, oy = px(object.cur_y) / kTilePx;
          if (occupies(other, ox, oy, x, y)) reason = "occupied";
          else if (strict && (occupies(other, ox, oy, x - 1, y) ||
              occupies(other, ox, oy, x + 1, y) || occupies(other, ox, oy, x, y - 1) ||
              occupies(other, ox, oy, x, y + 1))) reason = "next to building";
        } else if (px(object.cur_x) / kTilePx == x &&
                   px(object.cur_y) / kTilePx == y) reason = "unit in the way";
        if (reason) break;
      }
      if (!reason) for (const auto& state : w.side_state) for (const auto& q : state.queue) {
        if (&q == reservation || q.tile_x < 0 || q.started || q.object) continue;
        const auto& queued = rules_->type(q.type);
        if (occupies(queued, q.tile_x, q.tile_y, x, y) || (strict &&
            (occupies(queued, q.tile_x, q.tile_y, x - 1, y) ||
             occupies(queued, q.tile_x, q.tile_y, x + 1, y) ||
             occupies(queued, q.tile_x, q.tile_y, x, y - 1) ||
             occupies(queued, q.tile_x, q.tile_y, x, y + 1)))) reason = "reserved";
      }
    }
    cells.push_back({x, y, reason});
  }
  // The resource test is an OR over required channels and all body cells.
  // A missing deposit clears the entire original output mask.
  if ((need_a || need_b) && !deposit)
    for (auto& cell : cells) cell.blocked = "needs income resource";
  return cells;
}

bool GameSim::can_place(const World& w, int side, int type, int tx, int ty, const char** why,
    const QueueItem* reservation, int town) const {
  const auto cells = placement_cells(w, side, type, tx, ty, town, reservation);
  for (const auto& cell : cells) if (cell.blocked) { if (why) *why = cell.blocked; return false; }
  if (why) *why = "";
  return !cells.empty();
}

int GameSim::production_refund(const World& w, const QueueItem& item) const {
  if (!item.started) return 0;
  int64_t work = int64_t(item.total - item.remaining) * item.work_rate;
  int maximum = rules_->type(item.type).hp_max;
  if (item.object) {
    const Object* construction = w.find(item.object);
    if (!construction || !construction->alive || construction->removed) return 0;
    work = construction->hp;
    maximum = construction->hp_max;
  }
  // V: cancellation uses completed HP/work in 256 parts, not elapsed time.
  const int completed = int(std::clamp<int64_t>(work * 256 / std::max(1, maximum), 0, 256));
  return int(int64_t(item.paid) * (256 - completed) / 256);
}

void GameSim::cancel_production(World& w, SideState& side, size_t index) {
  const auto q = side.queue[index];
  if (rules_->type(q.type).kind == 2 && q.town >= 0 && q.town < int(w.ai_towns.size()))
    w.ai_towns[size_t(q.town)].science_timer = 0;
  side.money += production_refund(w, q);
  if (Object* o = w.find_mut(q.object); o && o->alive && !o->removed) {
    if (rules_->type(o->type).structure)
      block_footprint(rules_->type(o->type), px(o->cur_x) / kTilePx, px(o->cur_y) / kTilePx, -1);
    if (q.previous_type >= 0) {
      o->type = q.previous_type;
      const auto& old = rules_->type(o->type);
      o->hp = o->hp_max = old.hp_max; o->secondary_hp = old.secondary_hp;
      o->progress = 1000; o->set_anim(kAnimIdle); o->body_tick = -1;
      initialize_gold(w, *o); initialize_repair(w, *o);
      block_footprint(old, px(o->cur_x) / kTilePx, px(o->cur_y) / kTilePx, +1);
    } else {
      if (o->mover >= 0) {
        mover_->stop(uint32_t(o->mover));
        auto& agent = mover_->agents_mut()[size_t(o->mover)];
        agent.enabled = false; agent.radius = 0;
      }
      o->alive = false; retire(w, *o); o->hp = 0;
    }
  }
  side.queue.erase(side.queue.begin() + index);
}

void GameSim::initialize_gold(const World& w, Object& o) {
  const auto& h = rules_->type(o.type).harvest;
  o.gold_harvest = {};
  o.gold_harvest.last_clock = w.day_clock;
  int rate = int(((int64_t(h.rate_a) * 65536 / 100) + 128) >> 8);
  if (h.terrain) {
    int64_t sum = 0;
    int count = 0;
    int ca = int(((int64_t(h.rate_a) * 65536 / 100) * 2 + 256) >> 8);
    int cb = int(((int64_t(h.rate_b) * 65536 / 100) * 2 + 256) >> 8);
    for (int cell = 0; cell < 49; ++cell) if (h.occupancy[cell] == 2) {
      int x = px(o.cur_x) / kTilePx + cell % 7 - 3;
      int y = px(o.cur_y) / kTilePx + cell / 7 - 3;
      uint16_t v = w.resources.in(x, y) ? w.resources.at(x, y) : 0;
      sum += 2 * (v & 255) * ca + 2 * (v >> 8) * cb;
      ++count;
    }
    rate = count ? int((sum / count) >> 8) : 0;
  }
  o.gold_harvest.rate = rate;
  o.harvest_ready = true;
}

void GameSim::initialize_repair(const World& w, Object& o, int clock) {
  const auto& h = rules_->type(o.type).harvest;
  o.repair_harvest = {};
  o.repair_harvest.last_clock = clock < 0 ? w.day_clock : clock;
  o.repair_harvest.rate = int(((int64_t(h.repair_rate) * 65536 / 100) + 128) >> 8);
}

void GameSim::economy(World& w) {
  std::vector<uint32_t> completed;
  for (size_t s = 0; s < w.side_state.size(); s++) {
    SideState& ss = w.side_state[s];
    // Stable insertion order arbitrates cash and capacity. Keep the original
    // serial branch intact when training is off, including same-tick handover.
    std::vector<int> advanced;
    std::map<int, int> trainees;
    std::map<std::pair<int, int>, int> producers;
    for (size_t i = 0; i < ss.queue.size();) {
      QueueItem& q = ss.queue[i];
      if (q.object) {
        const auto* object = w.find(q.object);
        if (!object || !object->alive || object->removed) {
          if (rules_->type(q.type).kind == 2 && q.town >= 0 && q.town < int(w.ai_towns.size()))
            w.ai_towns[size_t(q.town)].science_timer = 0;
          ss.queue.erase(ss.queue.begin() + i); continue;
        }
      }
      const bool construction = modifications_.parallel_construction && rules_->type(q.type).structure &&
          upgrade_level(w.mission.towns[size_t(q.town)].race, q.type) < 0;
      const bool training = modifications_.parallel_training != 1 && !rules_->type(q.type).structure;
      const int producer = training ? training_producer(w, q.town, q.type) : -1;
      const auto group = std::make_pair(q.town, producer);
      if (training) {
        if (std::find(advanced.begin(), advanced.end(), q.town) != advanced.end() ||
            (modifications_.parallel_training == 0 ? producers[group] : trainees[q.town]) >=
                training_capacity(w, q.town, producer)) { ++i; continue; }
        ++trainees[q.town]; ++producers[group];
      } else if (!construction) {
        if (trainees[q.town] > 0 || std::find(advanced.begin(), advanced.end(), q.town) != advanced.end()) {
          // An ordinary building is a FIFO barrier between training batches.
          if (trainees[q.town] > 0) advanced.push_back(q.town);
          ++i; continue;
        }
        advanced.push_back(q.town);
      }
      const Object* hall = town_hall(w, q.town);
      // A missing producer suspends production rather than spawning at the side start.
      if (!hall || hall->side != int(s) || (hall->progress < 1000 && hall->id != q.object)) { ++i; continue; }
      const bool starting = !q.started;
      if (!q.started) {
        const auto& town = w.mission.towns[size_t(q.town)];
        const char* why = "";
        bool available = false;
        for (const auto& recipe : rules_->build_list(town.race, town.type))
          if (recipe.type == q.type) available = menu_ok(w, int(s), recipe, q.town, &why, &q);
        if (!available) { ++i; continue; }
        MenuItem offer;
        for (const auto& m : menu(w, int(s), q.town)) if (m.type == q.type) offer = m;
        if (ss.money < offer.price) { ++i; continue; }
        // Placement was checked at admission by the client; no site retest here.
        if (rules_->type(q.type).structure && !q.object) {
          if (!start_structure(w, int(s), q)) { ++i; continue; }
          // Spawning may reallocate the object vector.
          hall = town_hall(w, q.town);
        }
        q.started = true;
        q.paid = offer.price;
        // Production advances by an integer fraction of the target's maximum
        // health each tick. Truncation can extend the nominal duration.
        q.work_rate = offer.work_rate;
        q.total = q.remaining = std::max(1, offer.time);
        ss.money -= q.paid;
        if (q.town < int(w.ai_towns.size())) w.ai_towns[q.town].spent += q.paid;
        if (auto* object = w.find_mut(q.object)) {
          object->build_total = q.total;
          object->hp = 0;
        }
        if (ai_observer_ && std::any_of(w.mission.sides.begin(), w.mission.sides.end(),
            [s](const auto& side) { return side.index == int(s) && side.only_comp; })) {
          AiEvent event; event.kind = "production"; event.side = int(s); event.town = q.town;
          event.x = q.tile_x; event.y = q.tile_y; event.composition.at(size_t(q.type)) = 1;
          ai_observer_(tick_, event);
        }
      }
      if (q.paused) { ++i; continue; }
      if (q.remaining > 0 && q.work_rate > 0) --q.remaining;
      if (auto* o = w.find_mut(q.object)) {
        // Buildings use their actual health as the work clock. Damage delays
        // completion; it never causes another payment for the accepted item.
        const bool unfinished = o->progress < 1000;
        o->hp = int(std::min(int64_t(o->hp_max), int64_t(o->hp) + q.work_rate));
        if (q.work_rate > 0)
          q.remaining = int((int64_t(o->hp_max - o->hp) + q.work_rate - 1) / q.work_rate);
        o->build_elapsed = q.total - q.remaining;
        o->progress = q.remaining == 0 ? 1000 : std::min(999, int(int64_t(o->hp) * 1000 / std::max(1, o->hp_max)));
        if (q.remaining == 0) {
          o->set_anim(kAnimIdle); o->body_tick = -1;
          if (unfinished && rules_->type(o->type).kind == 7) o->turret_angle = int(next_rand() & 255);
        }
      }
      bool finished = false;
      if (q.remaining <= 0 && !starting) {
        if (q.object) {
          finished = true; completed.push_back(q.object);
          auto* object = w.find_mut(q.object);
          initialize_gold(w, *object);
          const int level = upgrade_level(w.mission.towns[size_t(q.town)].race, q.type);
          if (level >= 0) w.mission.towns[size_t(q.town)].type = level;
        }
        else {
          const auto& unit = rules_->type(q.type);
          const int bx = px(hall->cur_x), by = px(hall->cur_y);
          const int hx = bx / kTilePx, hy = by / kTilePx;
          const auto move_class = unit.large ? path::MoveClass::Large : path::MoveClass::Small;
          auto birth = [&](int x, int y) {
            if (x < 0 || y < 0 || x >= w.terrain.w * kTilePx || y >= w.terrain.h * kTilePx) return false;
            if (unit.mobile && nav_.disc_hits({to_fixed(x), to_fixed(y)}, unit.radius_px * 256, move_class)) return false;
            uint32_t id = spawn(w, q.type, int(s), x, y, 0, false);
            w.find_mut(id)->town = w.mission.towns[size_t(q.town)].index;
            w.find_mut(id)->tactic = w.mission.towns[size_t(q.town)].scenario_id;
            q.object = id;
            ++spawn_counter_; return true;
          };
          const int slot = int(spawn_counter_ % 5);
          finished = birth(bx + (slot - 2) * 26, by + rules_->type(hall->type).foot_h * 24 + 40);
          // The preferred exit can be covered by another construction mask.
          // Search deterministically for a collision-free exit; if none fits,
          // keep the paid item at zero rather than embedding its movement agent.
          for (int radius = 1; radius <= 16 && !finished; ++radius)
            for (int y = hy - radius; y <= hy + radius && !finished; ++y)
              for (int x = hx - radius; x <= hx + radius && !finished; ++x)
                if (std::max(std::abs(x - hx), std::abs(y - hy)) == radius)
                  finished = birth(x * kTilePx + kTilePx / 2, y * kTilePx + kTilePx / 2);
        }
      }
      if (finished) {
        if (q.town >= 0 && q.town < int(w.ai_towns.size())) {
          auto& strategy = w.ai_towns[size_t(q.town)];
          if (rules_->type(q.type).kind == 2) strategy.science_timer = 0;
          if (rules_->type(q.type).kind == 7) strategy.defence_enabled = true;
          if (upgrade_level(w.mission.towns[size_t(q.town)].race, q.type) >= 0)
            strategy.economy_enabled = true;
        }
        if (q.plan_town >= 0 && q.plan_town < int(w.ai_towns.size())) {
          auto& owner = w.ai_towns[size_t(q.plan_town)];
          if (owner.plan_generation == q.plan_generation && q.plan_entry >= 0 && q.plan_entry < int(owner.plan.size())) {
            auto& entry = owner.plan[size_t(q.plan_entry)];
            if (entry.type == q.type && entry.producer == q.town) entry.object = q.object;
          }
        }
        const int town = q.town;
        ss.queue.erase(ss.queue.begin() + i);
        // Completing the current object frees this town's lane immediately.
        if (training) { --trainees[town]; --producers[group]; }
        else if (!construction)
          advanced.erase(std::remove(advanced.begin(), advanced.end(), town), advanced.end());
      } else ++i;
    }
  }
  std::fill(w.repair_credits.begin(), w.repair_credits.end(), 0);
  // Gold starts at completion; repair keeps its creation clock but accrues only while active.
  for (uint32_t handle : object_order_.newest_first()) {
    Object& o = w.objects[handle - 1];
    if (o.removed || !o.alive || o.type < 0) continue;
    const TypeRules& r = rules_->type(o.type);
    if (!r.structure || std::find(completed.begin(), completed.end(), o.id) != completed.end()) continue;
    bool queued = false;
    for (const auto& state : w.side_state) for (const auto& q : state.queue) queued |= q.object == o.id;
    if (queued) continue;
    if (o.progress < 1000) {
      const int total = std::max(1, o.build_total);
      const int before = std::max(1, int(int64_t(o.hp_max) * o.build_elapsed / total));
      o.build_elapsed = std::min(total, o.build_elapsed + 1);
      o.progress = int(int64_t(o.build_elapsed) * 1000 / total);
      o.hp = std::min(o.hp_max, o.hp + std::max(1, int(int64_t(o.hp_max) * o.build_elapsed / total)) - before);
      if (o.progress >= 1000) {
        o.anim_state = kAnimIdle; o.anim_tick = 0; o.body_tick = -1; initialize_gold(w, o);
        if (r.kind == 7) o.turret_angle = int(next_rand() & 255);
      }
    } else if (o.side >= 0 && o.side < int(w.side_state.size())) {
      const auto& h = r.harvest;
      if (!o.harvest_ready) initialize_gold(w, o);
      int gain = harvest_tick(o.gold_harvest, o.gold_harvest.rate, w.day_clock, h.period, h.scheduled ? &h.dates : nullptr);
      if (o.town >= 0 && (o.type == 12 || o.type == 39 || o.type == 65)) {
        bool warehouse = false;
        for (const auto& other : w.objects)
          if (!other.removed && other.alive && other.side == o.side && other.town == o.town && other.progress >= 1000 &&
              (other.type == 18 || other.type == 40 || other.type == 70)) warehouse = true;
        // Exact rational form of the specified binary32 multiplier; no host long-double precision.
        if (warehouse) gain = int(std::min(int64_t(std::numeric_limits<int>::max()),
                                          int64_t(gain) * 11184811 / 8388608));
      }
      w.side_state[o.side].money += gain;
      if (o.side < 8) income_total_[o.side] += gain;
      int credits = h.repair_rate != 0 ? harvest_tick(o.repair_harvest, o.repair_harvest.rate, w.day_clock, h.repair_period) : 0;
      for (size_t ti = 0; ti < w.mission.towns.size(); ++ti)
        if (w.mission.towns[ti].index == o.town && w.mission.towns[ti].side == o.side) {
          w.repair_credits[ti] += credits * 100;
          w.ai_towns[ti].harvested += gain;
        }
    }
  }
}

// ---- orders, combat ----------------------------------------------------------------------------------------------

void GameSim::follow_tactics(World& w) {
  std::vector<TacticKey> updated;
  for (Object& o : w.objects) {
    if (!o.alive || o.removed || o.follow_tactic < 0) continue;
    auto own = w.unit_tactics.find(tactic_key(o));
    auto leader = w.unit_tactics.find({o.side, o.follow_tactic});
    if (leader == w.unit_tactics.end() || leader->second.members.empty() || o.tactic == o.follow_tactic) {
      o.follow_tactic = -1;
      if (o.order == uint8_t(Order::Follow) || o.resume == 3) {
        o.order = uint8_t(Order::Idle); o.target = 0; o.resume = 0; o.return_to_tactic = false;
        if (o.mover >= 0) mover_->stop(uint32_t(o.mover));
      }
      if (own != w.unit_tactics.end()) own->second.state = GroupState::Stopped;
      continue;
    }
    if (own == w.unit_tactics.end()) continue;
    o.dest_x = leader->second.x * kTilePx + 24; o.dest_y = leader->second.y * kTilePx + 24;
    if (o.order != uint8_t(Order::Follow)) continue;
    o.return_to_tactic = true;
    auto& t = own->second;
    if (std::find(updated.begin(), updated.end(), own->first) != updated.end()) continue;
    updated.push_back(own->first);
    if (!t.moving() || ++t.path_ticks > 36) path_tactic(t, o, leader->second.x, leader->second.y);
  }
}

void GameSim::finish_attack(Object& o) {
  o.order = uint8_t(resumed_order(o.resume));
  const bool return_to_anchor = o.idle_attack && o.attack_mode != AttackMode::Direct;
  o.target = 0; o.resume = 0; o.idle_attack = false;
  o.return_to_tactic = return_to_anchor;
  if (o.mover < 0) return;
  const uint32_t aid = uint32_t(o.mover);
  mover_->stop(aid);
}

void GameSim::record_hit(World& w, Object& target, uint32_t source) {
  target.last_hit_by = source;
  const Object* attacker = w.find(source);
  if (attacker && attacker->type >= 0 && rules_->type(attacker->type).kind != 7 &&
      !weapon_allied(w, target.side, attacker->side)) {
    refresh_tactics(w);
    auto own = w.unit_tactics.find(tactic_key(target));
    if (own != w.unit_tactics.end()) {
      const auto enemy = tactic_key(*attacker);
      auto& t = own->second;
      if (std::find(t.enemies.begin(), t.enemies.end(), enemy) == t.enemies.end()) t.enemies.push_back(enemy);
      t.urgent = true;
    }
  }
  // V: defence towers, friendly sources and sources without a tactic do
  // not pass the enemy-notification path (see unit_automatic_behaviour.md).
  if (!attacker || attacker->type < 0 || rules_->type(attacker->type).kind == 7 ||
      attacker->tactic < 0 || target.tactic < 0 || attacker->side < 0 || attacker->side >= 8 ||
      target.side < 0 || target.side >= 8 || attacker->side == target.side ||
      w.relation[target.side][attacker->side] == kFriend) return;
  script_.notify_attack(w, target, attacker->side);
}

bool GameSim::advance_aircraft(Object& o, path::Vec2 goal, bool attacking, int range) {
  const auto& r = rules_->type(o.type);
  const auto delta = goal - path::Vec2{o.cur_x, o.cur_y};
  if (r.cruise_height <= 0) {
    // Explicit fallback when no aircraft descriptor was supplied.
    if (path::len2(delta) <= int64_t(r.speed) * r.speed) {
      o.cur_x = goal.x; o.cur_y = goal.y;
      if (o.order != uint8_t(Order::Follow)) o.order = uint8_t(Order::Idle);
      o.set_anim(kAnimIdle);
    } else {
      const auto step = path::with_length(delta, r.speed);
      o.cur_x += step.x; o.cur_y += step.y; o.set_anim(kAnimMove);
    }
    return true;
  }
  const int distance = path::length(delta) / 256, maximum = r.speed / 256;
  const int desired = path::angle_of(delta.x, delta.y);
  int heading = (256 - o.body_angle) & 255;
  const int difference = ((desired - heading + 128) & 255) - 128;
  const int error = std::abs(difference);
  int turn = r.turn_rate;
  if (r.kind == 5 && attacking && error > 64 && distance < 2 * range) turn /= 3;
  turn = std::max(1, turn);
  const bool aligned = error < turn;
  heading = aligned ? desired : (heading + (difference < 0 ? -turn : turn)) & 255;
  o.body_angle = (256 - heading) & 255;
  const auto step = path::from_angle(heading, to_fixed(o.air_speed_px));
  o.cur_x += step.x; o.cur_y += step.y;
  if (r.kind == 5) {
    if (!attacking && distance < maximum + 24) {
      const int braking = 2 + (maximum * maximum / 2) / std::max(1, maximum * 3 + 24);
      o.air_speed_px = std::max(o.air_min_speed_px, o.air_speed_px - braking);
    } else if (error < 56) o.air_speed_px = std::min(maximum, o.air_speed_px + 2);
  } else {
    const int acceleration = maximum * maximum / 48 + 1;
    if (distance < 24 || (distance >= o.air_speed_px + 24 && error >= 56))
      o.air_speed_px = std::max(0, o.air_speed_px - acceleration);
    else if (distance >= o.air_speed_px + 24)
      o.air_speed_px = std::min(maximum, o.air_speed_px + acceleration);
    if (!attacking && distance < 24 && o.air_speed_px == 0 && o.order != uint8_t(Order::Follow))
      o.order = uint8_t(Order::Idle);
  }
  o.set_anim(kAnimMove);
  return aligned;
}

void GameSim::tower_presentation(World& w, Object& o) {
  if (o.hp_max <= 0) return;
  const int level = std::clamp(3 - int((int64_t(o.hp) * 4 - 1) / o.hp_max), 0, 3);
  bool changed = level != o.tower_damage_level;
  if (changed) {
    o.tower_damage_level = level; o.tower_damage_sound = 0;
    // The stage effect restarts when damage crosses a boundary in either direction.
    std::erase_if(w.effects, [&](const Effect& e) { return e.source == o.id && e.loop && e.anim >= 154 && e.anim <= 156; });
    if (level) {
      combat_sound(w, 150 + level, o);
      o.tower_damage_sound = w.combat_sounds.back().sound;
      w.combat_sounds.pop_back();
    }
    if (level == 3) o.tower_spark_ticks = 1;
  }
  if (level) {
    CombatSound cue;
    cue.source = (uint64_t(1) << 62) | o.id;
    cue.set = uint32_t(150 + level); cue.sound = o.tower_damage_sound;
    cue.x = o.cur_x; cue.y = o.cur_y; cue.side = o.side; cue.loop = true;
    w.combat_sounds.push_back(cue);
  }
  if (o.tower_spark_ticks > 0) --o.tower_spark_ticks;
  if (level == 3 && o.tower_spark_ticks == 0) {
    const int offset = int(next_rand() % 29) - 14;
    decoration(w, 105, 0, o.cur_x + to_fixed(offset), o.cur_y + to_fixed(1), 80, o.side, o.id);
    o.tower_spark_ticks = 3;
  }
}

void GameSim::run_tower(World& w, Object& o) {
  const auto& r = rules_->type(o.type);
  auto usable = [&](const Object* target) {
    if (!target || !target->alive || target->removed || !damageable(*target) || ferry_protected(*target)) return false;
    if (rules_->sight() && !object_visible(w, o.side, *target)) return false;
    const auto shot = rules_->attack(o.type, target->type, !w.hostile(o.side, target->side));
    return shot.damage_known && shot.getters_known && shot.damage > 0 &&
        weapon_in_range(r, int64_t(px(target->cur_x)) - px(o.cur_x),
                        int64_t(px(target->cur_y)) - px(o.cur_y),
                        weapon_reach(r, rules_->type(target->type), shot));
  };
  if (o.target && !usable(w.find(o.target))) o.target = 0;
  // G: nearest eligible enemy substitutes for the original tactic's scoring.
  if (!o.target && (o.cooldown == 0 || o.cooldown < (256 / r.turn_rate) / 2)) {
    if (const auto* target = nearest_enemy(w, o)) o.target = target->id;
  }
  if (o.release_target) {
    const auto frame = rules_->attack_frame(o.type, o.facing, o.attack_tick, o.turret_angle);
    if (frame.active) {
      if (frame.fire) if (auto* target = w.find_mut(o.release_target); target && target->alive && !target->removed) {
        const auto shot = rules_->attack(o.type, target->type, !w.hostile(o.side, target->side));
        if (shot.damage_known && shot.damage > 0) fire(w, o, *target, shot.damage);
      }
    } else {
      o.release_target = 0; o.attack_tick = -1; o.set_anim(kAnimIdle);
    }
    return;
  }
  auto* target = w.find_mut(o.target);
  if (!target) return;
  const int wanted = (256 - path::angle_of(target->cur_x - o.cur_x, target->cur_y - o.cur_y)) & 255;
  const int difference = ((wanted - o.turret_angle + 128) & 255) - 128;
  if (std::abs(difference) >= r.turn_rate) {
    o.turret_angle = (o.turret_angle + (difference < 0 ? -r.turn_rate : r.turn_rate)) & 255;
    return;
  }
  o.turret_angle = wanted;
  const auto* reassigned = nearest_enemy(w, o);
  if (!reassigned || reassigned->id != o.target) {
    o.target = reassigned ? reassigned->id : 0;
    return; // a changed assignment must be aimed before starting its shot
  }
  if (o.cooldown || !usable(target)) return;
  const auto shot = rules_->attack(o.type, target->type, !w.hostile(o.side, target->side));
  o.cooldown = shot.reload; o.has_fired = true;
  o.turret_reload_tick = -1;
  o.anim_state = kAnimAttack; o.anim_tick = 0; o.attack_tick = 0;
  if (rules_->attack_frame(o.type, o.facing, 0, o.turret_angle).known) {
    o.release_target = target->id; o.target = 0;
    // Defence tests frame zero on the following tick, then advances it.
    o.attack_tick = -1;
  } else {
    // G: asset-free worlds retain the established immediate-release fallback.
    fire(w, o, *target, shot.damage); o.target = 0;
  }
}

void GameSim::run_orders(World& w) {
  // Ground navigation remains a batch with stable member reservation priority.
  // Combat and object callbacks below follow the newest-first logical pool.
  for (auto& o : w.objects) {
    if (o.removed || !o.alive || o.type < 0 || o.progress < 1000 || o.release_target || o.carrier) continue;
    const auto& r = rules_->type(o.type);
    if (r.kind == 7 || r.flier) continue;
    const bool walking = o.order == uint8_t(Order::Move) || o.order == uint8_t(Order::AttackMove) ||
        o.order == uint8_t(Order::Follow) || (o.order == uint8_t(Order::Idle) && o.return_to_tactic);
    if (!walking) continue;
    const auto& tactic = w.unit_tactics.at(tactic_key(o));
    member_step(w, o, tactic.x, tactic.y, false);
  }
  for (uint32_t handle : object_order_.newest_first()) {
    Object& o = w.objects[handle - 1];
    if (o.removed || o.type < 0) continue;
    if (!o.alive) {
      if (o.regen_service_ticks > 0) --o.regen_service_ticks;
      if (++o.corpse_ticks > (rules_->type(o.type).structure ? 249 : kCorpseTicks)) { retire(w, o); }
      continue;
    }
    const TypeRules& r = rules_->type(o.type);
    if (o.cooldown > 0) o.cooldown--;
    if (r.flier && o.render_height < r.cruise_height) ++o.render_height;
    if (o.progress < 1000) {
      if (o.regen_service_ticks > 0) --o.regen_service_ticks;
      continue;
    }
    o.hp = regenerated_hp(r, o.hp, o.regen_service_ticks > 0);
    if (o.regen_service_ticks > 0) --o.regen_service_ticks;
    path::Agent* ag = o.mover >= 0 ? &mover_->agents_mut()[size_t(o.mover)] : nullptr;
    bool moving = ag && ag->state == path::AgentState::Moving;
    bool flight_advanced = false;

    if (r.kind == 7) {
      if (o.turret_reload_tick >= 0 && o.turret_reload_tick < std::numeric_limits<int64_t>::max()) ++o.turret_reload_tick;
      if (o.cooldown == 12 && !o.release_target && data::kTypeAnims[o.type].anim2)
        o.turret_reload_tick = 0;
      if (r.armed) run_tower(w, o);
      tower_presentation(w, o);
      continue;
    }
    if (o.release_target) {
      if (ag && moving) mover_->stop(uint32_t(o.mover));
      advance_attack(w, o);
      continue;
    }

    if (o.carrier) continue;
    const auto& tactic = w.unit_tactics.at(tactic_key(o));
    const bool walking_order = o.order == uint8_t(Order::Move) || o.order == uint8_t(Order::AttackMove) || o.order == uint8_t(Order::Follow);
    if (walking_order || (o.order == uint8_t(Order::Idle) && o.return_to_tactic)) {
      if (r.flier) {
        advance_aircraft(o, {to_fixed(o.dest_x), to_fixed(o.dest_y)}, false);
        flight_advanced = true;
      } else {
        moving = ag && ag->state == path::AgentState::Moving;
        if (!tactic.moving() && !tactic.lost && !moving && o.order != uint8_t(Order::Follow)) o.order = uint8_t(Order::Idle);
      }
    }

    if (!r.armed || o.boarding || o.type == 84 ||
        (o.type == 88 && !(o.source == ObjectSource::Johnka ? o.vessel_route : o.vessel_enabled))) continue;
    // Fighters can acquire during a flight order in every mode. Other members
    // use the mode gates and the tactic's existing enemy table.
    const bool engage_moving = r.kind == 5 || o.attack_mode == AttackMode::Aggressive || o.attack_mode == AttackMode::Balanced;
    if (o.order == uint8_t(Order::Idle) || (engage_moving && walking_order)) {
      if (const Object* e = nearest_enemy(w, o)) {
        o.idle_attack = true;
        o.resume = o.order == uint8_t(Order::Follow) ? 3 : o.order == uint8_t(Order::Move) ? 2 :
            o.order == uint8_t(Order::AttackMove) ? 1 : 0;
        o.order = uint8_t(Order::Attack); o.target = e->id;
      }
    }
    if (o.order != uint8_t(Order::Attack)) continue;
    Object* t = w.find_mut(o.target);
    const bool lost_chase = t && r.kind == 0 &&
        (pursuit_distance(o,*t) > 1152 || !object_visible(w,o.side,*t));
    const bool lost_air_sight = t && r.kind == 3 && !object_visible(w,o.side,*t);
    // Ground tactics constrain member steps, allowing a listed chase target
    // beyond the anchor leash. Aircraft retain their separate sight-loss gate.
    if (!t || t->removed || !t->alive || !damageable(*t) || ferry_protected(*t) || lost_chase || lost_air_sight) {
      const bool automatic = o.idle_attack;
      finish_attack(o);
      if (automatic) {
        if (const auto* replacement = nearest_enemy(w, o)) {
          o.resume = o.order == uint8_t(Order::Follow) ? 3 : o.order == uint8_t(Order::Move) ? 2 :
              o.order == uint8_t(Order::AttackMove) ? 1 : 0;
          o.order = uint8_t(Order::Attack); o.target = replacement->id; o.idle_attack = true;
        }
      }
      continue;
    }
    // Local assignment reads the existing table every ready tick and accepts
    // only a fireable enemy; the chase target remains independently retained.
    if (o.idle_attack && o.cooldown == 0) {
      if (const auto* fire = nearest_enemy(w, o, true)) t = w.find_mut(fire->id);
    }
    const TypeRules& tr = rules_->type(t->type);
    const auto shot = rules_->attack(o.type, t->type, weapon_allied(w, o.side, t->side));
    if (!shot.damage_known || !shot.getters_known || shot.damage <= 0) continue;
    bool flight_aligned = true;
    if (r.kind == 3 && o.resume && !flight_advanced) {
      advance_aircraft(o, {to_fixed(o.dest_x), to_fixed(o.dest_y)}, false);
      if (o.order == uint8_t(Order::Idle)) o.resume = 0;
      o.order = uint8_t(Order::Attack); // arrival ends movement, not the retained bombing target
    }
    if (r.kind == 5) {
      if (!flight_advanced) flight_aligned = advance_aircraft(o, {t->cur_x, t->cur_y}, true, shot.range_px);
      else {
        const int desired = path::angle_of(t->cur_x - o.cur_x, t->cur_y - o.cur_y);
        const int difference = ((desired + o.body_angle + 128) & 255) - 128;
        flight_aligned = std::abs(difference) < r.turn_rate;
      }
    }
    const int64_t reach = weapon_reach(r, tr, shot);
    if (weapon_in_range(r, int64_t(px(t->cur_x)) - px(o.cur_x), int64_t(px(t->cur_y)) - px(o.cur_y), reach)) {
      if (ag && moving && ag->tile_step) continue; // finish the running tile before firing
      if (ag && moving) mover_->stop(uint32_t(o.mover));
      int f = facing_from(px(t->cur_x) - px(o.cur_x), px(t->cur_y) - px(o.cur_y));
      if (f >= 0) o.facing = uint8_t(f);
      const int ax = t->cur_x - o.cur_x, ay = t->cur_y - o.cur_y;
      if (ax || ay) {
        o.turret_angle = (256 - path::angle_of(ax, ay)) & 255;
        if (!r.flier && !data::kTypeAnims[o.type].anim2) o.body_angle = o.turret_angle;
      }
      if (o.cooldown == 0 && (r.kind != 5 || flight_aligned)) {
        // Descriptor damage/reload feed provisional projectile flight; direct weapons hit immediately.
        const bool siege = r.flier || r.weapon.klass == 8 || r.weapon.klass == 11 ||
            ((r.kind == 4 || r.kind == 6 || r.kind == 9) && (r.weapon.klass == 0 || r.weapon.klass == 3));
        o.cooldown = std::max(1, shot.reload + (siege ? 0 : 1));
        if (r.kind == 0) {
          const int animation_ticks = rules_->marine_attack_ticks(o.type, o.facing);
          o.cooldown = std::max({1, shot.reload + 1, animation_ticks + 1});
        }
        o.has_fired = true;
        o.anim_state = kAnimAttack; o.anim_tick = 0; o.attack_tick = 0;
        if (rules_->attack_frame(o.type, o.facing, 0).known) {
          o.attack_facing = o.facing;
          o.release_target = t->id;
          advance_attack(w, o);
        } else {
          // G: without resource timing, preserve the asset-free immediate-release fallback.
          fire(w, o, *t, shot.damage);
        }
        if (r.kind == 5) {
          o.dest_x = px(t->cur_x); o.dest_y = px(t->cur_y);
          finish_attack(o);
          if (o.order == uint8_t(Order::Idle)) o.order = uint8_t(Order::Move);
        }
        if (r.flier) {
          o.attack_tick = -1;
          o.set_anim(o.air_speed_px ? kAnimMove : kAnimIdle);
        }
      }
    } else if (o.attack_mode != AttackMode::Direct &&
               !(o.attack_mode == AttackMode::Defensive && tactic.moving()) && ag && !moving) {
      if (o.idle_attack) {
        // V: member position and candidate steps, rather than the target centre,
        // are constrained by the tile leash. A retained target can be outside it.
        member_step(w, o, px(t->cur_x) / kTilePx, px(t->cur_y) / kTilePx, true);
      } else {
        // Explicit focus orders retain their existing independent pursuit policy.
        // Their tactic-level focus/urgent path arbitration remains G.
        uint32_t aid = uint32_t(o.mover);
        mover_->order_move(&aid, 1, {t->cur_x, t->cur_y});
      }
    }
  }
}

void GameSim::advance_attack(World& w, Object& source) {
  const auto frame = rules_->attack_frame(source.type, source.attack_facing, source.attack_tick);
  if (!frame.active) {
    source.release_target = 0;
    source.attack_facing = 0;
    source.set_anim(kAnimIdle);
    return;
  }
  source.anim_state = kAnimAttack;
  source.facing = source.attack_facing;
  source.body_angle = source.turret_angle = source.attack_facing * 32;
  source.cur_x += to_fixed(frame.dx);
  source.cur_y += to_fixed(frame.dy);
  if (source.mover >= 0) mover_->agents_mut()[size_t(source.mover)].pos = {source.cur_x, source.cur_y};
  if (!frame.fire) return;
  auto* target = w.find_mut(source.release_target);
  if (!target || !target->alive || target->removed) return;
  // V: release reselects the weapon for the retained victim; it does not restart CanFire.
  const auto shot = rules_->attack(source.type, target->type, weapon_allied(w, source.side, target->side));
  if (shot.damage_known && shot.damage > 0) fire(w, source, *target, shot.damage);
}

void GameSim::decoration(World& w, int anim, int slot, Fixed x, Fixed y, int height, int side, uint32_t source) {
  Effect e;
  e.anim = anim; e.slot = slot; e.x = e.prev_x = x; e.y = e.prev_y = y;
  e.height = height; e.side = side; e.source = source;
  e.lifetime = data::effect_lifetime(anim, slot);
  if (anim == 27) {
    e.lifetime = 28; // G: synthetic fallback without the original sprite resource.
    if (const auto* inputs = rules_->sight()) {
      const auto animation = inputs->effects.anim(anim);
      int duration = 0;
      for (int frame = 0; frame < animation.frame_count(slot); ++frame)
        duration += std::max(1, int(animation.frame(slot, frame).duration));
      if (duration > 0) e.lifetime = duration;
    }
  }
  for (const auto& info : data::kEffectAnims) if (info.id == anim) e.kind = info.owner;
  if (e.lifetime > 0) w.effects.push_back(e);
}

void GameSim::fire(World& w, const Object& source, Object& target, int damage) {
  fire_weapon(w, rules_->type(source.type).weapon, source, target, damage);
}

void GameSim::damage_object(World& w, Object& target, int damage, const Effect& hit) {
  if (damage <= 0 || !target.alive || target.removed || target.carrier ||
      !damageable(target) || ferry_protected(target) || rules_->type(target.type).service_damage_protected) return;
  trace_combat("damage", hit, target.id, target.hp, target.hp - damage);
  target.hp -= damage; record_hit(w, target, hit.source);
  if (target.hp <= 0) kill(w, target);
}

void GameSim::impact_weapon(World& w, int weapon, const Effect& hit) {
  const int klass = rules_->weapon_class(weapon);
  if (klass == 7) {
    Effect blast = hit; blast.payload_id = weapon;
    apply_blast(w, blast);
    return;
  }
  int candidates = 0;
  for (auto& o : w.objects) {
    if (!o.alive || o.removed || o.carrier || !damageable(o) || ferry_protected(o)) continue;
    const auto& r = rules_->type(o.type);
    int damage = 0;
    if (contains_point(o, r, hit.x, hit.y)) {
      if (candidates++ == kWeaponQueryLimit) break;
      auto shot = rules_->weapon(weapon, r, weapon_allied(w, hit.side, o.side));
      if (shot.damage_known) damage = shot.damage;
    }
    damage_object(w, o, damage, hit);
  }
}

void GameSim::fire_weapon(World& w, const WeaponRules& weapon, const Object& source, Object& target, int damage) {
  if (!damageable(target) || target.carrier || ferry_protected(target)) return;
  if (weapon.klass == 7) {
    // V: a standalone area hit resolves at the target position plus two pixels
    // vertically. It has no travelling projectile or hostile-only victim gate.
    Effect hit;
    hit.trace_id = ++next_trace_id_; hit.source = source.id; hit.target = target.id; hit.side = source.side;
    hit.kind = data::EffectClass::SplashDamage; hit.payload_id = weapon.payload_id;
    hit.x = target.cur_x; hit.y = target.cur_y + to_fixed(2);
    trace_combat("launch", hit); trace_combat("impact", hit);
    if (weapon.impact_anim) decoration(w, weapon.impact_anim, int(next_rand() % 3), hit.x, hit.y, 0, hit.side);
    apply_blast(w, hit);
    return;
  }
  if (weapon.klass == 8) {
    // The reference stores sixteen positions and ten dispatch buckets, not flying rockets.
    for (int i = 0; i < 16; ++i) {
      Effect e;
      e.trace_id = ++next_trace_id_; e.source = source.id; e.target = target.id; e.side = source.side;
      e.delay_ticks = int(next_rand() % 10);
      const int radius = weapon.spread_px > 0 ? int(next_rand() % weapon.spread_px) : 0;
      const auto scatter = path::from_angle(int(next_rand() & 255), to_fixed(radius));
      e.x = e.prev_x = e.end_x = target.cur_x + scatter.x;
      e.y = e.prev_y = e.end_y = target.cur_y + scatter.y;
      e.payload_id = weapon.payload_id; e.impact_anim = weapon.impact_anim;
      e.height = target.render_height; e.flight = true;
      trace_combat("launch", e); w.effects.push_back(e);
    }
    return;
  }
  if (!weapon.components.empty()) {
    const auto offset = path::with_length({target.cur_y - source.cur_y, source.cur_x - target.cur_x},
                                          weapon.spread_px * 256);
    for (size_t i = 0; i < weapon.components.size(); ++i) {
      const auto& child = weapon.components[i];
      auto shot = rules_->weapon(child.id, rules_->type(target.type), weapon_allied(w, source.side, target.side));
      Object muzzle = source;
      const int sign = i == 0 ? 1 : -1;
      muzzle.cur_x += sign * offset.x; muzzle.cur_y += sign * offset.y;
      if (shot.damage_known) fire_weapon(w, child, muzzle, target, shot.damage);
    }
    return;
  }
  int dx = target.cur_x - source.cur_x, dy = target.cur_y - source.cur_y;
  int angle = (256 - path::angle_of(dx, dy)) & 255;
  if (weapon.klass == 11) {
    Effect e;
    e.trace_id = ++next_trace_id_; e.source = source.id; e.side = source.side;
    e.flame = true; e.anim = weapon.anim; e.kind = data::EffectClass::FireThrow;
    e.slot = data::direction32_from_angle(angle); e.angle = angle;
    e.lifetime = weapon.duration; e.splash_px = weapon.range;
    e.height = source.render_height;
    const auto offset = path::from_angle((256 - angle) & 255, to_fixed(24));
    e.x = e.prev_x = source.cur_x + offset.x; e.y = e.prev_y = source.cur_y + offset.y;
    trace_combat("launch", e); w.effects.push_back(e);
    return;
  }
  if (weapon.hit_anim)
    decoration(w, weapon.hit_anim, 0, target.cur_x, target.cur_y, target.render_height, source.side);
  if (weapon.muzzle_anim) {
    const int facing = source.turret_angle >= 0 ? source.turret_angle : source.facing * 32;
    const auto offset = path::from_angle((256 - facing) & 255, to_fixed(20));
    decoration(w, weapon.muzzle_anim, 0, source.cur_x + offset.x, source.cur_y + offset.y, 0, source.side);
  }
  if (weapon.anim == 0) {
    Effect hit;
    hit.trace_id = ++next_trace_id_; hit.source = source.id; hit.target = target.id; hit.side = source.side;
    hit.x = source.cur_x; hit.y = source.cur_y;
    hit.height = rules_->type(source.type).kind == 7 ? rules_->type(source.type).launch_height : source.render_height;
    trace_combat("launch", hit);
    hit.x = target.cur_x; hit.y = target.cur_y;
    trace_combat("impact", hit);
    if (weapon.klass == 4 || weapon.klass == 5) {
      // Central sweep and two flanking sectors are separate reference scans.
      const int direction = source.facing * 32;
      for (int pass = 0; pass < 3; ++pass) for (auto& o : w.objects) {
        if (!o.alive || o.removed || o.carrier || o.id == source.id) continue;
        const int offset = pass == 0 ? 0 : pass == 1 ? -25 : 25;
        if (!in_sector(source, o, direction + offset, pass == 0 ? 20 : 30)) continue;
        auto shot = rules_->weapon(weapon.id, rules_->type(o.type), weapon_allied(w, source.side, o.side));
        damage_object(w, o, pass == 0 ? shot.damage : shot.damage / 2, hit);
      }
    } else {
      damage_object(w, target, damage, hit);
      if (weapon.klass == 10) {
        if (auto* attacker = w.find_mut(source.id); attacker && attacker->alive)
          attacker->hp = int(std::min(int64_t(attacker->hp_max), int64_t(attacker->hp) + damage / 3));
      } else if (weapon.klass == 6) {
        int candidates = 0;
        for (auto& o : w.objects) {
          const auto& r = rules_->type(o.type);
          if (!o.alive || o.removed || o.carrier || !damageable(o) || ferry_protected(o)) continue;
          const int dx = px(o.cur_x) - px(source.cur_x);
          const int dy = px(o.cur_y) - o.render_height - px(source.cur_y);
          if (dx <= -48 - kHitHalfWidth || dx >= 48 + kHitHalfWidth ||
              dy <= -48 - kHitBottom || dy >= 48 + kHitTop) continue;
          if (candidates++ == kWeaponQueryLimit) break;
          if (!weapon_allied(w, source.side, o.side) && !r.flier && (r.category_e8 || r.category_f4))
            o.cooldown = int(std::min(int64_t(std::numeric_limits<int>::max()), int64_t(o.cooldown) + 18));
        }
      }
    }
    combat_sound(w, weapon.sound_set, source);
    if (weapon.klass == 13) {
      // G: retain the owner's centre as the origin until the native shot-origin
      // input is resolved. The inspected trail uses 30-pixel, jittered steps.
      path::Vec2 point{source.cur_x, source.cur_y};
      const path::Vec2 goal{target.cur_x, target.cur_y};
      for (int count = 0; count < 10000; ++count) {
        const auto delta = path::Vec2{goal.x - point.x, goal.y - point.y};
        const int distance = path::length(delta) / 256;
        if (distance <= 30) break;
        const int spread = std::max(0, 64 - 960 / distance);
        const int jitter = spread ? int(next_rand() % (2 * spread)) - spread : 0;
        const int direction = (256 - path::angle_of(delta.x, delta.y) + jitter + 4) & 248;
        decoration(w, data::kBeamSegmentAnim, direction / 8, point.x, point.y, 0, source.side);
        const auto step = path::from_angle((256 - direction) & 255, to_fixed(30));
        point.x += step.x; point.y += step.y;
      }
    }
    return;
  }
  Effect e;
  e.trace_id = ++next_trace_id_;
  e.kind = weapon.klass == 0 ? data::EffectClass::BallExpl : weapon.klass == 3 ? data::EffectClass::Axe :
           data::EffectClass::Arrow;
  e.source = source.id; e.target = target.id; e.side = source.side;
  e.anim = weapon.anim; e.angle = angle;
  auto sequence = data::projectile_sequence(e.kind, angle);
  e.slot = sequence.slot; e.loop = sequence.loop;
  e.x = e.prev_x = source.cur_x; e.y = e.prev_y = source.cur_y;
  e.end_x = target.cur_x; e.end_y = target.cur_y;
  // Snapshot aim; ball projectiles retain a separate vertical fall.
  e.speed = std::max(1, weapon.speed) * 256;
  e.damage = damage; e.flight = true;
  e.height = rules_->type(source.type).kind == 7 ? rules_->type(source.type).launch_height : source.render_height;
  e.end_height = target.render_height;
  if (weapon.klass == 0 || weapon.klass == 3) e.payload_id = weapon.payload_id;
  if (weapon.klass == 3) {
    e.weapon_id = weapon.id;
    // The straight projectile clamps its destination to the record range.
    const auto delta = path::Vec2{e.end_x - e.x, e.end_y - e.y};
    if (path::len2(delta) > int64_t(to_fixed(weapon.range)) * to_fixed(weapon.range)) {
      const auto step = path::with_length(delta, to_fixed(weapon.range));
      e.end_x = e.x + step.x; e.end_y = e.y + step.y;
    }
    const auto velocity = path::with_length({e.end_x - e.x, e.end_y - e.y}, e.speed);
    e.velocity_x = velocity.x; e.velocity_y = velocity.y;
  }
  // Deltaplan arrows dispatch an explosion at the endpoint rather than a direct hit.
  if (weapon.klass == 1 && weapon.payload_id >= 0) e.payload_id = weapon.payload_id;
  if (weapon.klass == 0) {
    e.payload_id = weapon.payload_id;
    e.end_y += to_fixed(2);
    const path::Vec2 delta{e.end_x - e.x, e.end_y - e.y};
    const auto velocity = path::with_length(delta, std::max(0, weapon.speed) * 256);
    e.velocity_x = velocity.x; e.velocity_y = velocity.y;
    e.altitude = to_fixed(rules_->type(source.type).kind == 7 ? rules_->type(source.type).launch_height :
                         (rules_->type(source.type).flier || source.render_height) ? source.render_height : 24);
    e.height = e.altitude / 256;
    const int duration = weapon.speed > 0 ? path::length(delta) / (weapon.speed * 256) : 0;
    e.gravity = duration > 0 ? int(int64_t(e.altitude) * 2 / (int64_t(duration) * duration)) : 2 * 256;
  }
  e.impact_anim = weapon.impact_anim; e.splash_px = weapon.splash_px; e.shockwave = weapon.shockwave;
  trace_combat("launch", e);
  w.effects.push_back(e);
}

void GameSim::apply_blast(World& w, const Effect& e) {
  for (auto& o : w.objects) {
    if (!o.alive || o.removed || o.carrier || !damageable(o) || ferry_protected(o)) continue;
    const int distance = int(combat_distance(int64_t(o.cur_x / 256) - e.x / 256,
                                           int64_t(o.cur_y / 256) - e.y / 256));
    const int damage = rules_->blast_damage(e.payload_id, rules_->type(o.type), distance);
    if (damage <= 0) { trace_combat("miss", e, o.id, o.hp, o.hp); continue; }
    damage_object(w, o, damage, e);
  }
}

void GameSim::advance_effects(World& w, bool projectiles) {
  // Move the old list aside: impacts/deaths may append new decorations without invalidating iteration.
  auto effects = std::move(w.effects);
  w.effects.clear();
  std::vector<Effect> survivors;
  for (size_t i = effects.size(); i-- > 0;) {
    auto e = effects[i];
    const bool projectile = e.projectile_pool || e.flight || e.flame || e.weapon_id >= 0 || e.payload_id >= 0;
    if (projectile != projectiles) { survivors.push_back(e); continue; }
    e.projectile_pool = projectile;
    e.prev_x = e.x; e.prev_y = e.y;
    if (e.flame) {
      const auto* source = w.find(e.source);
      if (!source || e.age >= e.lifetime) continue;
      e.side = source->side;
      const int angle = source->turret_angle >= 0 ? source->turret_angle : source->facing * 32;
      const auto offset = path::from_angle((256 - angle) & 255, to_fixed(24));
      e.x = source->cur_x + offset.x; e.y = source->cur_y + offset.y;
      e.angle = angle; e.slot = data::direction32_from_angle(angle);
      e.height = source->render_height;
      const auto direction = path::from_angle((256 - angle) & 255, to_fixed(e.splash_px));
      // Segment/box intersection. Object extents remain the engine's provisional boxes.
      for (auto& victim : w.objects) {
        if (!victim.alive || victim.removed || victim.type < 0) continue;
        const auto& type = rules_->type(victim.type);
        const bool allied = e.side == victim.side || (e.side >= 0 && e.side < 8 && victim.side >= 0 &&
            victim.side < 8 && w.relation[e.side][victim.side] == kFriend);
        const int amount = rules_->flame_damage(type, allied, victim.id == e.source);
        if (amount <= 0) continue;
        const int rx = to_fixed(type.structure ? type.foot_w * 24 : type.radius_px);
        const int ry = to_fixed(type.structure ? type.foot_h * 24 : type.radius_px);
        // Test both endpoints and crossings of the four box edges using integer ratios.
        const int64_t x = int64_t(e.x) - victim.cur_x, y = int64_t(e.y) - victim.cur_y;
        const int64_t ex = x + direction.x, ey = y + direction.y;
        bool hit = (x >= -rx && x < rx && y >= -ry && y < ry) ||
                   (ex >= -rx && ex < rx && ey >= -ry && ey < ry);
        if (direction.x) for (int edge : {-rx, rx - 1}) {
          const int64_t n = edge - x, d = direction.x;
          if ((d > 0 && n >= 0 && n <= d) || (d < 0 && n <= 0 && n >= d)) {
            const int64_t cross = y + int64_t(direction.y) * n / d;
            hit = hit || (cross >= -ry && cross < ry);
          }
        }
        if (direction.y) for (int edge : {-ry, ry - 1}) {
          const int64_t n = edge - y, d = direction.y;
          if ((d > 0 && n >= 0 && n <= d) || (d < 0 && n <= 0 && n >= d)) {
            const int64_t cross = x + int64_t(direction.x) * n / d;
            hit = hit || (cross >= -rx && cross < rx);
          }
        }
        if (!hit) continue;
        damage_object(w, victim, amount, e);
      }
      if (++e.age < e.lifetime) survivors.push_back(e);
      continue;
    }
    if (e.delay_ticks >= 0) {
      if (e.delay_ticks-- > 0) { survivors.push_back(e); continue; }
    }
    if (!e.flight) {
      if (e.weapon_id >= 0) { // class 3's visual tail drifts without further hits
        e.x += e.velocity_x; e.y += e.velocity_y;
      }
      if (e.source && e.loop && e.anim == 27) {
        const auto* o = w.find(e.source);
        if (!o || !o->alive || o->removed) continue;
      }
      if (e.source && e.loop && e.anim != 27) {
        const auto* o = w.find(e.source);
        if (!o || !o->alive || o->removed || o->hp_max <= 0 || int64_t(o->hp) * 4 > int64_t(o->hp_max) * 3) continue;
        int stage = 3 - int((int64_t(4) * o->hp - 1) / o->hp_max);
        e.anim = 153 + stage;
        e.x = o->cur_x; e.y = o->cur_y + 256;
      }
      ++e.age;
      if (e.loop) e.age %= std::max(1, e.lifetime);
      if (e.age < e.lifetime || e.loop) survivors.push_back(e);
      continue;
    }
    const bool ball = e.kind == data::EffectClass::BallExpl;
    path::Vec2 delta{e.end_x - e.x, e.end_y - e.y};
    if (e.weapon_id >= 0 && rules_->weapon_class(e.weapon_id) == 3) {
      e.x += e.velocity_x; e.y += e.velocity_y; ++e.age;
      trace_combat("position", e);
      int candidates = 0;
      for (auto& o : w.objects) {
        if (!o.alive || o.removed || o.carrier || !damageable(o) || ferry_protected(o)) continue;
        const auto& r = rules_->type(o.type);
        if (!contains_point(o, r, e.x, e.y)) continue;
        if (candidates++ == kWeaponQueryLimit) break;
        damage_object(w, o, rules_->contact_damage(e.weapon_id, r, weapon_allied(w, e.side, o.side)), e);
      }
      delta = {e.end_x - e.x, e.end_y - e.y};
      if (path::len2(delta) >= int64_t(e.speed) * e.speed) {
        survivors.push_back(e); continue;
      }
      // Secondary impact occurs at the clamped aim point; contact ticks have
      // their own damage and must not deliver the kill-time estimate as a hit.
      Effect hit = e; hit.x = e.end_x; hit.y = e.end_y;
      trace_combat("impact", hit);
      if (e.payload_id > 0) impact_weapon(w, e.payload_id, hit);
      if (e.impact_anim) decoration(w, e.impact_anim, int(next_rand() % 3), hit.x, hit.y, 0, e.side);
      e.flight = false; e.loop = false; e.slot = 32; e.age = 0;
      e.lifetime = data::effect_lifetime(e.anim, e.slot);
      if (e.lifetime > 0) survivors.push_back(e);
      continue;
    } else if (ball) {
      e.x += e.velocity_x; e.y += e.velocity_y;
      e.altitude -= e.vertical_speed; e.vertical_speed += e.gravity;
      e.height = std::max(0, e.altitude / 256); ++e.age;
      trace_combat("position", e);
      if (e.altitude > 0) { survivors.push_back(e); continue; }
    } else if (path::len2(delta) > int64_t(e.speed) * e.speed) {
      // G: linear height interpolation preserves the muzzle and snapshotted aim
      // while projectile subpixel trajectories await reference measurement.
      const int distance = path::length(delta);
      if (distance > 0) e.height += int(int64_t(e.end_height - e.height) * e.speed / distance);
      auto step = path::with_length(delta, e.speed);
      e.x += step.x; e.y += step.y; e.age++;
      trace_combat("position", e);
      survivors.push_back(e);
      continue;
    }
    if (!ball) { e.x = e.end_x; e.y = e.end_y; e.height = e.end_height; }
    trace_combat("impact", e);
    if (e.impact_anim) decoration(w, e.impact_anim, int(next_rand() % 3), e.x, e.y, 0, e.side);
    if (e.shockwave == data::kShockwaveAnim) decoration(w, e.shockwave, 0, e.x, e.y, 0, e.side);
    if (e.payload_id > 0) {
      impact_weapon(w, e.payload_id, e);
      continue;
    }
    for (auto& o : w.objects) {
      if (!o.alive || o.removed || o.carrier || !damageable(o) || ferry_protected(o)) continue;
      int64_t dx = int64_t(o.cur_x) - e.x, dy = int64_t(o.cur_y) - e.y;
      bool splash = e.splash_px > 0 && w.hostile(e.side, o.side) &&
                    dx * dx + dy * dy <= int64_t(e.splash_px * 256) * (e.splash_px * 256);
      bool direct_hit = o.id == e.target;
      if (direct_hit && e.kind == data::EffectClass::Arrow) {
        const auto& bounds = rules_->type(o.type).combat_bounds;
        const int64_t x = int64_t(e.x / 256) - o.cur_x / 256;
        const int64_t y = int64_t(e.y / 256) - e.height - o.cur_y / 256 + o.render_height;
        direct_hit = x >= bounds[0] && x < bounds[2] && y >= bounds[1] && y < bounds[3];
      }
      if (!direct_hit && !splash) {
        trace_combat("miss", e, o.id, o.hp, o.hp);
        continue;
      }
      damage_object(w, o, e.damage, e);
    }
  }
  std::reverse(survivors.begin(), survivors.end());
  survivors.insert(survivors.end(), w.effects.begin(), w.effects.end());
  w.effects = std::move(survivors);
  if (projectiles) {
    for (const auto& o : w.objects) {
      if (!o.alive || o.removed || o.progress < 1000 || !rules_->type(o.type).structure || o.hp_max <= 0 ||
          int64_t(o.hp) * 4 > int64_t(o.hp_max) * 3) continue;
      bool exists = false;
      for (const auto& e : w.effects) if (e.loop && e.source == o.id) { exists = true; break; }
      if (!exists) {
        int stage = 3 - int((int64_t(4) * o.hp - 1) / o.hp_max);
        decoration(w, 153 + stage, 0, o.cur_x, o.cur_y + 256, 0, o.side, o.id);
        w.effects.back().loop = true;
      }
    }
  }
}

void GameSim::sync_movement(World& w) {
  for (Object& o : w.objects) {
    if (o.removed || o.mover < 0) continue;
    const path::Agent& a = mover_->agents()[size_t(o.mover)];
    if (!o.alive || !a.enabled) { continue; }
    o.cur_x = a.pos.x; o.cur_y = a.pos.y;
    bool mv = a.state == path::AgentState::Moving;
    if (mv) {
      int f = facing_from(a.vel.x, a.vel.y);
      if (f >= 0) o.facing = uint8_t(f);
    }
    bool shooting = o.release_target || (o.anim_state == kAnimAttack && o.anim_tick < 8);
    if (!shooting) o.set_anim(mv ? kAnimMove : kAnimIdle);
  }
}

void GameSim::update_animation_state(World& w) {
  for (Object& o : w.objects) {
    if (o.removed || !o.alive) continue;
    const auto& r = rules_->type(o.type);
    const bool turret = o.type >= 0 && o.type < 90 && data::kTypeAnims[o.type].anim2 != 0;
    if (r.kind == 7) {
      o.construction_overlay = o.progress < 1000;
      continue; // simulation owns the continuous tower heading
    }
    if (o.release_target) {
      o.facing = o.attack_facing;
      o.body_angle = o.turret_angle = o.attack_facing * 32;
      continue;
    }
    if (o.body_angle < 0) o.body_angle = o.facing * 32;
    if (o.turret_angle < 0) o.turret_angle = o.body_angle;
    // Use actual displacement, including the final flight step. This is an
    // integer flight model; resource-driven Bird cycle alignment remains open.
    const int dx = o.cur_x - o.prev_x, dy = o.cur_y - o.prev_y;
    if (dx || dy) o.body_angle = (256 - path::angle_of(dx, dy)) & 255;
    if (r.flier && !(o.anim_state == kAnimAttack && o.anim_tick < 8))
      o.set_anim(o.body_moving ? kAnimMove : kAnimIdle);
    if (o.order == uint8_t(Order::Attack)) {
      const Object* target = w.find(o.target);
      if (target && target->alive && !target->removed) {
        const int tx = target->cur_x - o.cur_x, ty = target->cur_y - o.cur_y;
        if (tx || ty) {
          const int aim = (256 - path::angle_of(tx, ty)) & 255;
          o.turret_angle = aim;
          if (!r.flier && !turret && !o.body_moving) o.body_angle = aim;
        }
      }
    } else if (!turret) o.turret_angle = o.body_angle;
    o.facing = uint8_t(data::direction_from_angle(o.body_angle));
    if (r.kind == 7) o.construction_overlay = o.progress < 1000;
    // V12 supplies phase initiation and travel. Here only established finite
    // resource phases complete; absent resources never imply an instant phase.
    const bool boat = r.kind == 8 || o.source == ObjectSource::Boat;
    const auto* inputs = rules_->sight();
    if (boat && !is_ferry(o) && inputs && inputs->sprites.boat_phase_complete(o.transport_phase, o.orientation, o.anim_tick)) {
      if (o.transport_phase == int(data::BoatPhase::Opening)) o.transport_phase = int(data::BoatPhase::Open);
      else {
        if (o.transport_phase == int(data::BoatPhase::Turning)) o.orientation ^= 1;
        o.transport_phase = int(data::BoatPhase::Closed);
      }
      o.anim_tick = 0;
    }
  }
}

// The persistent side grid stores brightness, with an explored ceiling of 32.
void GameSim::update_fog(World& w) {
  const SightData* inputs = rules_->sight();
  if (!inputs || w.terrain.w <= 0 || w.terrain.h <= 0) return;
  int mw = w.terrain.w + 1, mh = w.terrain.h + 2;
  std::vector<uint8_t> glow(size_t(mw) * mh, inputs->daylight[w.mission.tileset != 0][w.day_clock]);
  for (const Object& o : w.objects) {
    if (o.removed || !o.alive) continue;
    const auto st = object_sprite_state(o, w.side_color(o.side));
    int mask = inputs->sprites.light_mask(st);
    if (mask >= 1 && mask <= 16)
      stamp_sight(glow, mw, mh, inputs->mask(mask), px(o.cur_x), px(o.cur_y), false);
  }
  for (const Effect& e : w.effects) {
    auto frame = inputs->effects.anim(e.anim).at_tick(e.slot, e.age, e.loop);
    if (frame.light >= 1 && frame.light <= 16)
      stamp_sight(glow, mw, mh, inputs->mask(frame.light), px(e.x), px(e.y), false);
  }
  if (w.visibility.sides.empty()) w.visibility.sides.resize(w.side_state.size());
  bool changed = false;
  std::vector<uint8_t> vision(glow.size());
  for (size_t side = 0; side < w.visibility.sides.size(); side++) {
    VisFile::Layer& l = w.visibility.sides[side];
    if (l.w != mw || l.h != mh || l.v.size() != size_t(mw) * mh) {
      VisFile::Layer expanded;
      expanded.w = mw; expanded.h = mh; expanded.v.assign(size_t(mw) * mh, 0);
      if (l.w == w.terrain.w && l.h == w.terrain.h && l.v.size() == size_t(l.w) * l.h)
        for (int y = 0; y < l.h; ++y)
          for (int x = 0; x < l.w; ++x)
            expanded.v[size_t(y) * mw + x] = w.visibility_brightness ? l.v[size_t(y) * l.w + x] :
                uint8_t(152 - std::min(152, int(l.v[size_t(y) * l.w + x])));
      l = std::move(expanded); changed = true;
    }
    std::fill(vision.begin(), vision.end(), uint8_t(152));
    for (const Object& o : w.objects) {
      if (o.removed || !o.alive || o.side != int(side)) continue;
      int mask = rules_->type(o.type).vision_mask;
      if (o.source == ObjectSource::Boat || o.source == ObjectSource::Johnka) mask = 71;
      stamp_sight(vision, mw, mh, inputs->mask(mask), px(o.cur_x), px(o.cur_y), true);
    }
    for (const auto& camera : w.script_cameras)
      if (camera.active && camera.side == int(side))
        stamp_sight(vision, mw, mh, inputs->mask(camera.mask), camera.x, camera.y, true);
    // An OR reduction preserves the exact change flag while allowing the byte
    // merge to vectorize without a conditional store for every map vertex.
    uint8_t difference = 0;
    for (size_t i = 0; i < glow.size(); i++) {
      const uint8_t lit = uint8_t(glow[i] > vision[i] ? glow[i] - vision[i] : 0);
      const uint8_t nv = std::max(std::min(l.v[i], uint8_t(32)), lit);
      difference |= uint8_t(nv ^ l.v[i]);
      l.v[i] = nv;
    }
    changed |= difference != 0;
  }
  if (!w.visibility_brightness) changed = true;
  w.visibility_brightness = true;
  if (changed) w.fog_version++;
}

void GameSim::combat_sound(World& w, int set, const Object& source, int volume_offset) {
  if (set <= 0) return;
  CombatSound cue;
  cue.set = uint32_t(set); cue.x = source.cur_x; cue.y = source.cur_y;
  cue.side = source.side; cue.volume_offset = volume_offset;
  if (const auto* inputs = rules_->audio()) {
    const auto members = inputs->bank.sound_set(cue.set);
    if (!members.empty()) cue.sound = members[next_rand() % members.size()];
  }
  w.combat_sounds.push_back(cue);
}

void GameSim::choose_scene_sounds(World& w) {
  w.sound_choices.clear();
  const auto* inputs = rules_->audio();
  if (!inputs) return;
  std::map<uint64_t, SoundChoice> loops;
  auto choose = [&](uint64_t source, uint32_t set, bool loop) {
    const auto members = inputs->bank.sound_set(set);
    if (members.empty()) return;
    auto old = sound_loops_.find(source);
    SoundChoice choice;
    if (loop && old != sound_loops_.end() && old->second.set == set) choice = old->second;
    else {
      choice.source = source; choice.set = set; choice.loop = loop;
      choice.sound = members[next_rand() % members.size()];
      choice.pitch = next_rand();
    }
    if (loop) loops[source] = choice;
    w.sound_choices.push_back(choice);
  };
  auto frame = [&](const data::SpriteRef& ref, uint64_t source) {
    if (!ref.valid()) return;
    if (ref.sound_entry && ref.sound > 0) choose(source, uint32_t(ref.sound), false);
    if (ref.loop_sound > 0) choose(source, uint32_t(ref.loop_sound), true);
  };
  // G: reuse supported animation producers; native per-object emission timing remains open.
  // Random choices precede all presentation visibility, distance and device filtering.
  for (uint32_t handle : object_order_.newest_first()) {
    const auto& object = w.objects[handle - 1];
    if (object.removed) continue;
    const bool fire = object.alive && std::any_of(w.effects.begin(), w.effects.end(),
        [&](const auto& effect) { return effect.loop && effect.source == object.id; });
    const auto frames = inputs->sprites.sound_frames(object_sprite_state(object, w.side_color(object.side)), !fire);
    for (size_t i = 0; i < frames.size(); ++i) frame(frames[i], uint64_t(object.id) << 16 | i);
  }
  for (size_t i = w.effects.size(); i-- > 0;) {
    const auto& effect = w.effects[i];
    data::AnimSet animation(inputs->units.get(0x515, uint32_t(effect.anim)));
    frame(animation.at_tick(effect.slot, effect.age, effect.loop), (uint64_t(1) << 63) |
        (uint64_t(effect.source) << 32) | (uint64_t(uint16_t(effect.anim)) << 16) | uint16_t(effect.slot));
  }
  sound_loops_ = std::move(loops);
}

void GameSim::tick(World& w) {
  auto previous_sounds = std::move(w.combat_sounds);
  w.combat_sounds.clear();
  tick_++;
  std::stable_sort(pending_.begin(), pending_.end(), [](const Command& a, const Command& b) { return a.side < b.side; });
  for (Command& c : pending_) {
    log_.push_back({tick_, c});
    if (c.side < 7) apply(w, c);
  }
  pending_.clear();
  if (paused_) {
    for (const auto& cue : previous_sounds) if (cue.loop) w.combat_sounds.push_back(cue);
    w.sound_choices.clear();
    for (const auto& [source, choice] : sound_loops_) w.sound_choices.push_back(choice);
    for (const auto& e : w.effects) if (e.flight) trace_combat("position", e);
    ++w.tick;
    return;
  }
  w.day_clock = (w.day_clock + 1) % kDayTicks;
  for (auto& o : w.objects) {
    if (o.removed) continue;
    ++o.anim_tick;
    if (o.attack_tick >= 0 || (o.release_target && rules_->type(o.type).kind == 7)) ++o.attack_tick;
  }
  advance_effects(w, false);
  if (script_.loaded() && !w.original_save) script_.tick(*this, w);
  economy(w);
  run_ai(w);
  maintain_town_marks(w);
  service_towns(w);
  capture_towns(w);
  think_tactics(w);
  follow_tactics(w);
  run_orders(w);
  service_facilities(w);
  // Cooperation follows ownership changes from capture and scripted gifts.
  if (modifications_.unit_unstick) for (const auto& object : w.objects)
    if (object.mover >= 0) mover_->agents_mut()[size_t(object.mover)].team = object.side;
  mover_->tick();
  // Keep continuous collision steering from carrying an automatic ground step
  // outside the tile leash. Members already outside can still return inward.
  for (const auto& o : w.objects) {
    if (!o.alive || o.removed || !o.idle_attack || o.mover < 0) continue;
    auto it = w.unit_tactics.find(tactic_key(o));
    if (it == w.unit_tactics.end()) continue;
    auto& a = mover_->agents_mut()[size_t(o.mover)];
    const auto& t = it->second;
    const int reach = tactic_reach(o.attack_mode);
    auto outside = [&](path::Vec2 p) { return tactic_norm(px(p.x) / kTilePx - t.x, px(p.y) / kTilePx - t.y) > reach; };
    if (a.tile_step && !outside(a.prev_pos) && outside(a.pos)) {
      a.pos = a.prev_pos; a.vel = {}; a.state = path::AgentState::Arrived;
    }
  }
  sync_movement(w);
  advance_effects(w, true);
  transport_tick(w);
  for (auto& o : w.objects) {
    if (o.removed || !o.alive) continue;
    const bool moving = o.cur_x != o.prev_x || o.cur_y != o.prev_y;
    o.body_tick = moving == o.body_moving ? o.body_tick + 1 : 0;
    o.body_moving = moving;
  }
  update_animation_state(w);
  choose_scene_sounds(w);
  if (w.outcome == kRunning && w.script_side >= 0 && w.script_side < 8)
    w.outcome = w.side_outcome[w.script_side];
  update_fog(w);
  update_building_memory(w);
  ++w.tick;
}

void GameSim::script_order(World& w, const std::vector<uint32_t>& ids, int pxx, int pyy, bool attack_move) {
  pxx = std::clamp(pxx, 0, std::max(0, w.width_px() - 1));
  pyy = std::clamp(pyy, 0, std::max(0, w.height_px() - 1));
  // Script orders bypass the side check of player commands: apply per owning side directly (not logged: scripts are deterministic).
  std::vector<uint32_t> members, shore_agents;
  for (uint32_t id : ids) {
    Object* o = w.find_mut(id);
    if (!o || o->removed || !o->alive || is_ferry(*o)) continue;
    const TypeRules& r = rules_->type(o->type);
    if (!(r.mobile || r.flier)) continue;
    o->order = uint8_t(attack_move ? Order::AttackMove : Order::Move);
    o->dest_x = pxx; o->dest_y = pyy; o->target = 0; o->resume = 0;
    o->follow_tactic = -1;
    if (o->boarding && o->mover >= 0) shore_agents.push_back(uint32_t(o->mover));
    else members.push_back(o->id);
  }
  move_tactic(w, members, pxx, pyy);
  if (!shore_agents.empty()) mover_->order_move(shore_agents.data(), int(shore_agents.size()), {to_fixed(pxx), to_fixed(pyy)});
}

void GameSim::script_stop(World& w, const std::vector<uint32_t>& ids) {
  for (uint32_t id : ids) {
    Object* o = w.find_mut(id);
    if (!o || o->removed || !o->alive || is_ferry(*o)) continue;
    if (o->vessel_route && o->mover >= 0) {
      auto& agent = mover_->agents_mut()[size_t(o->mover)];
      agent.enabled = true; agent.pos = agent.prev_pos = {o->cur_x, o->cur_y};
    }
    o->vessel_route = false;
    o->boarding = 0;
    o->order = uint8_t(Order::Idle); o->target = 0; o->resume = 0;
    o->idle_attack = false; o->return_to_tactic = false;
    if (auto it = w.unit_tactics.find(tactic_key(*o)); it != w.unit_tactics.end()) {
      it->second.state = GroupState::Stopped; it->second.merging = false; it->second.lost = false;
      it->second.path.clear(); it->second.enemies.clear();
    }
    o->idle_anchor_x = px(o->cur_x); o->idle_anchor_y = px(o->cur_y);
    o->follow_tactic = -1;
    if (o->mover >= 0) mover_->stop(uint32_t(o->mover));
  }
}

void GameSim::capture_towns(World& w) {
  // V: squared tile distances, <5 for capture, 4/8 tiles for defence.
  // G: stable object order substitutes for the reference spatial-list scan.
  for (size_t i = w.mission.towns.size(); i-- > 0;) {
    const auto* hall = town_hall(w, int(i));
    if (!hall || hall->progress < 1000) continue;
    const int owner = hall->side;
    if (owner < 0 || owner >= 8) continue;
    uint32_t candidate = 0;
    const int radius = w.mission.towns[i].type == 0 ? 4 : 8;
    const auto count = std::count_if(w.objects.begin(), w.objects.end(), [](const auto& o) { return !o.removed; });
    const bool spatial = count > 4 * radius * radius;
    bool defended = false;
    for (const auto& object : w.objects) {
      if (!object.alive || object.removed || object.type < 0 || object.side < 0 || object.side >= 8) continue;
      const auto& type = rules_->type(object.type);
      const int64_t dx = px(object.cur_x) / kTilePx - px(hall->cur_x) / kTilePx;
      const int64_t dy = px(object.cur_y) / kTilePx - px(hall->cur_y) / kTilePx;
      const auto distance = dx * dx + dy * dy;
      // Ordinary buildings (including the hall) answer false to +0xfc;
      // defence structures answer true, even the unarmed shipyard.
      if ((object.side == owner || (!spatial && w.relation[owner][object.side] == kFriend)) &&
          (type.kind != 2) && distance <= radius * radius)
        defended = true;
      if (object.side != owner && w.relation[owner][object.side] != kFriend &&
          !type.flier && distance < 5) {
        candidate = object.id;
      }
    }
    // V: an active Defence in the town's construction helper also protects it.
    // The engine's active queue object represents that helper's current object.
    for (const auto& item : w.side_state[size_t(owner)].queue)
      if (item.started && item.town == int(i)) {
        const auto* object = w.find(item.object);
        if (object && object->alive && !object->removed && rules_->type(object->type).kind == 7)
          defended = true;
      }
    if (candidate && !defended) change_town_owner(w, int(i), w.find(candidate)->side, true);
  }
}

void GameSim::transfer_objects(World& w, const std::vector<uint32_t>& ids, int recipient) {
  if (recipient < 0 || recipient >= int(w.side_state.size())) return;
  script_stop(w, ids);
  for (auto id : ids) {
    auto* object = w.find_mut(id);
    if (!object || !object->alive) continue;
    object->side = recipient;
    if (object->mover >= 0) mover_->agents_mut()[size_t(object->mover)].team = recipient;
  }
}

void GameSim::script_gift_group(World& w, const std::vector<uint32_t>& ids, int recipient, int group, int scenario) {
  if (recipient < 0 || recipient >= int(w.side_state.size()) || group < 0) return;
  transfer_objects(w, ids, recipient);
  for (auto id : ids) {
    auto* member = w.find_mut(id);
    if (!member || !member->alive) continue;
    member->tactic = group; member->transient_tactic = 0; member->town = -1;
    member->attack_mode = AttackMode::Balanced;
  }
  refresh_tactics(w);
  // V: the new controller copies ScenarioId; individual object IDs are unchanged.
  if (auto found = w.unit_tactics.find({recipient, group}); found != w.unit_tactics.end())
    found->second.scenario_id = scenario;
  w.tactic_attacked_by.erase({recipient, group});
}

void GameSim::transfer_town(World& w, int town, int recipient) {
  change_town_owner(w, town, recipient, false);
}

void GameSim::change_town_owner(World& w, int town, int recipient, bool captured) {
  if (town < 0 || town >= int(w.mission.towns.size()) || recipient < 0 ||
      recipient >= int(w.side_state.size())) return;
  auto& definition = w.mission.towns[size_t(town)];
  const int previous = definition.side;
  if ((captured && previous == recipient) || previous < 0 || previous >= int(w.side_state.size())) return;
  auto computer = [&](int side) {
    return std::any_of(w.mission.sides.begin(), w.mission.sides.end(),
        [side](const auto& s) { return s.index == side && s.only_comp; });
  };
  const bool refund = !captured || (computer(previous) && !computer(recipient));
  if (previous >= 0 && previous < int(w.side_state.size())) {
    auto& state = w.side_state[size_t(previous)];
    for (size_t i = 0; i < state.queue.size();) {
      auto& item = state.queue[i];
      if (item.town != town) { ++i; continue; }
      if (captured && !refund && item.started && rules_->type(item.type).structure) {
        // The current building survives with its paid work and frozen rate.
        auto continuing = item;
        continuing.plan_town = continuing.plan_entry = -1;
        continuing.plan_generation = 0;
        w.side_state[size_t(recipient)].queue.push_back(continuing);
        state.queue.erase(state.queue.begin() + i);
      } else {
        // Waiting items are unpaid; a captured trainee is discarded without refund.
        if (!refund) item.paid = 0;
        cancel_production(w, state, i);
      }
    }
  }
  // G: allocate a deterministic side-local group in place of reference tactic pointers.
  int receiving_group = 0;
  if (captured) {
    auto used = [&](int group) {
      return std::any_of(w.objects.begin(), w.objects.end(), [&](const auto& o) {
        return o.side == previous && o.tactic == group;
      }) || std::any_of(w.mission.towns.begin(), w.mission.towns.end(), [&](const auto& t) {
        return t.side == previous && t.scenario_id == group;
      });
    };
    while (used(receiving_group)) ++receiving_group;
  }
  std::vector<uint32_t> members, retained;
  for (auto& object : w.objects)
    if (object.alive && object.side == previous && object.town == definition.index) {
      // A separate group may remember its home town without being a direct member.
      if (!captured && object.tactic != definition.scenario_id && !object.town_hall) continue;
      if (!captured || rules_->type(object.type).structure) members.push_back(object.id);
      else {
        object.town = -1;
        object.tactic = receiving_group;
        if (object.source == ObjectSource::Town) object.source = ObjectSource::Team;
        retained.push_back(object.id);
      }
    }
  if (captured) script_stop(w, retained);
  transfer_objects(w, members, recipient);
  definition.side = recipient;
  if (captured) {
    if (size_t(town) < w.town_speed.size()) w.town_speed[size_t(town)] = 1;
    auto changed = [&](uint32_t id) {
      const auto* o = w.find(id);
      return !o || !o->alive || std::find(members.begin(), members.end(), id) != members.end();
    };
    auto& old = w.side_state[size_t(previous)];
    if (old.selected_tactic == definition.scenario_id) {
      old.selected_tactic = -1;
      old.selected_ids.clear();
    }
    old.selected_ids.erase(std::remove_if(old.selected_ids.begin(), old.selected_ids.end(), changed), old.selected_ids.end());
    for (auto& group : old.groups) group.erase(std::remove_if(group.begin(), group.end(), changed), group.end());
    w.selection.ids.erase(std::remove_if(w.selection.ids.begin(), w.selection.ids.end(), changed), w.selection.ids.end());
  }
  if (size_t(town) < w.town_state.size()) {
    auto& state = w.town_state[size_t(town)];
    state.side = recipient;
    state.marked.clear();
    state.repair_mode = RepairMode::Off;
  }
  if (size_t(town) < w.ai_towns.size()) w.ai_towns[size_t(town)] = {};
}

void GameSim::script_kill(World& w, uint32_t id) {
  Object* o = w.find_mut(id);
  if (o && o->alive) kill(w, *o);
}

void GameSim::teleport(World& w, uint32_t id, int pxx, int pyy) {
  Object* o = w.find_mut(id);
  if (!o) return;
  const auto& r = rules_->type(o->type);
  if (r.structure && o->alive && !o->removed) block_footprint(r, px(o->cur_x) / kTilePx, px(o->cur_y) / kTilePx, -1);
  o->teleport(to_fixed(pxx), to_fixed(pyy));
  o->idle_anchor_x = pxx; o->idle_anchor_y = pyy;
  if (r.structure && o->alive && !o->removed) block_footprint(r, pxx / kTilePx, pyy / kTilePx, +1);
  if (o->mover >= 0) {
    path::Agent& a = mover_->agents_mut()[size_t(o->mover)];
    a.pos = a.prev_pos = a.win_start = {to_fixed(pxx), to_fixed(pyy)};
  }
}

uint64_t GameSim::state_hash(const World& w) const {
  uint64_t h = 1469598103934665603ull;
  auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
  // Hash contract 2: fixed-width integer values, ordered containers and explicit sizes.
  // Rules and loaded sight resources must be identical (content compatibility is separate).
  mix(2); mix(initial_modifications_.bits()); mix(modifications_.bits()); mix(w.tick); mix(w.script_side); mix(bool(w.original_save));
  if (w.skirmish) mix(0x534b49524d495348ull); // distinguish the explicit launch mode; retain normal replay hashes
  mix(w.terrain.w); mix(w.terrain.h); mix(w.mission.tileset);
  mix(w.resources.w); mix(w.resources.h); mix(w.resources.v.size());
  for (auto value : w.resources.v) mix(value);
  mix(w.mission.sides.size());
  for (const auto& s : w.mission.sides) {
    mix(s.index); mix(s.race); mix(s.start_x); mix(s.start_y); mix(s.neutral); mix(s.only_comp);
    mix(s.disabled.size()); for (int type : s.disabled) mix(type);
    mix(s.cameras.size());
    for (const auto& camera : s.cameras) for (int value : camera) mix(value);
  }
  mix(w.script_cameras.size());
  for (const auto& camera : w.script_cameras) {
    mix(camera.side); mix(camera.index); mix(camera.x); mix(camera.y); mix(camera.mask);
    mix(camera.ticks_left); mix(camera.active); mix(camera.latest);
  }
  mix(w.mission.paths.size());
  for (const auto& path : w.mission.paths) {
    mix(path.size()); for (const auto& point : path) { mix(point.first); mix(point.second); }
  }
  mix(pending_.size());
  for (const auto& c : pending_) {
    mix(uint8_t(c.type)); mix(c.side); mix(uint32_t(c.a)); mix(uint32_t(c.b)); mix(uint32_t(c.c));
    mix(c.ids.size()); for (uint32_t id : c.ids) mix(id);
  }
  mix(w.day_clock);
  mix(w.mission.towns.size());
  for (const TownDef& t : w.mission.towns) { mix(uint32_t(t.index)); mix(uint32_t(t.type)); mix(uint32_t(t.race)); mix(t.side); mix(t.x); mix(t.y); mix(t.scenario_id); }
  mix(w.ai_towns.size());
  for (const auto& s : w.ai_towns) {
    mix(s.phase); mix(s.science_timer); mix(s.target_town); mix(s.remaining);
    mix(s.defence_enabled); mix(s.elapsed); mix(s.harvested); mix(s.spent); mix(s.last_alert);
    if (!s.economy_enabled) mix(0x45434f4e);
    mix(s.random); mix(s.plan_generation);
    if (s.wanted_type != 90) { mix(0x57414e54); mix(s.wanted_type); }
    if (s.plan_target_town != -1) { mix(0x504c414e); mix(s.plan_target_town); }
    if (s.expansion) {
      mix(0x45585041); mix(s.expansion->priority); mix(s.expansion->preferences.size());
      for (int preference : s.expansion->preferences) mix(uint32_t(preference));
    }
    mix(s.knowledge.size());
    for (const auto& record : s.knowledge) { mix(record.town); for (int n : record.counts) mix(n); }
    mix(s.plan.size());
    for (const auto& entry : s.plan) { mix(entry.type); mix(entry.producer); mix(entry.object); }
    mix(s.known_towns.size()); for (int town : s.known_towns) mix(town);
  }
  mix(w.town_speed.size()); for (int speed : w.town_speed) mix(speed);
  mix(w.repair_credits.size()); for (int credits : w.repair_credits) mix(credits);
  if (!sound_loops_.empty()) {
    mix(0x534f554e44); mix(sound_loops_.size());
    for (const auto& [source, choice] : sound_loops_) {
      mix(source); mix(choice.set); mix(choice.sound); mix(choice.pitch);
    }
  }
  mix(object_order_.state_hash());
  mix(tick_); mix(random_); mix(paused_); mix(spawn_counter_); mix(w.objects.size());
  for (const Object& o : w.objects) {
    mix(uint8_t(o.source)); mix(uint32_t(o.prev_x)); mix(uint32_t(o.prev_y));
    mix(uint32_t(o.town)); mix(o.harvest_ready);
    for (const auto* h : {&o.gold_harvest, &o.repair_harvest}) { mix(h->accumulated); mix(h->rate); mix(h->last_clock); mix(h->cursor); }
    mix(o.id); mix(uint32_t(o.type)); mix(uint32_t(o.side)); mix(uint32_t(o.hp)); mix(uint32_t(o.cur_x)); mix(uint32_t(o.cur_y));
    // Transport state joins the digest only when present, preserving pinned hashes of non-transport worlds.
    const bool vessel_state = is_transport(o.type) || o.carrier || o.boarding || !o.vessel_enabled ||
                              o.vessel_route || o.vessel_arrived || o.landing_x || o.landing_y || !o.cargo.empty();
    if (vessel_state) {
      mix(o.carrier); mix(o.boarding); mix(o.vessel_enabled); mix(o.vessel_route); mix(o.vessel_arrived);
      mix(o.landing_x); mix(o.landing_y); mix(o.cargo.size());
      mix(o.boat_state); mix(o.ferry_boarded); mix(o.ferry_phase); mix(o.ferry_wait); mix(o.ferry_direction);
      mix(o.ferry_request); mix(o.ferry_destination); mix(o.ferry_group_side);
      mix(kFerryInvulnerableWhileSailing);
      for (auto id : o.cargo) mix(id);
    }
    mix(uint8_t(o.attack_mode)); mix(uint32_t(o.follow_tactic)); mix(o.order); mix(o.target); mix(uint32_t(o.cooldown)); mix(o.alive); mix(o.removed); mix(uint32_t(o.progress));
    if (o.release_target) { mix(o.release_target); mix(o.attack_facing); }
    mix(uint32_t(o.render_height)); mix(uint32_t(o.destruction_radius));
    if (o.air_speed_px || o.air_min_speed_px) { mix(0x414952); mix(o.air_speed_px); mix(o.air_min_speed_px); }
    mix(uint32_t(o.transport_phase)); mix(uint32_t(o.orientation)); mix(o.construction_overlay); mix(o.has_fired);
    mix(o.body_tick); mix(o.attack_tick); mix(o.body_moving); mix(o.anim_tick);
    mix(uint32_t(o.body_angle)); mix(uint32_t(o.turret_angle));
    if (rules_->type(o.type).kind == 7) {
      mix(o.turret_reload_tick); mix(o.tower_damage_level); mix(o.tower_spark_ticks); mix(o.tower_damage_sound);
    }
    mix(o.facing); mix(o.anim_state); mix(uint32_t(o.corpse_ticks));
    mix(uint32_t(o.idle_anchor_x)); mix(uint32_t(o.idle_anchor_y)); mix(o.idle_attack); mix(o.return_to_tactic);
    mix(uint32_t(o.dest_x)); mix(uint32_t(o.dest_y)); mix(o.resume); mix(uint32_t(o.build_elapsed)); mix(uint32_t(o.build_total));
    mix(uint32_t(o.town)); mix(o.town_hall); mix(o.defence);
    mix(uint32_t(o.secondary_hp)); mix(uint32_t(o.regen_service_ticks));
    mix(uint32_t(o.hp_max)); mix(uint32_t(o.tactic)); mix(uint64_t(o.transient_tactic)); mix(uint32_t(o.scenario)); mix(o.last_hit_by); mix(uint32_t(o.mover)); mix(o.anim_variant);
  }
  mix(w.effects.size());
  for (const auto& e : w.effects) {
    mix(uint32_t(e.kind)); mix(e.source); mix(e.target); mix(uint32_t(e.side));
    mix(e.anim); mix(e.slot); mix(e.angle); mix(uint32_t(e.x)); mix(uint32_t(e.y));
    mix(uint32_t(e.end_x)); mix(uint32_t(e.end_y)); mix(uint32_t(e.height));
    mix(uint32_t(e.prev_x)); mix(uint32_t(e.prev_y));
    mix(e.age); mix(e.lifetime); mix(e.speed); mix(e.damage); mix(e.splash_px);
    mix(e.impact_anim); mix(e.shockwave); mix(e.payload_id); mix(e.weapon_id); mix(e.flight); mix(e.loop); mix(e.projectile_pool);
    mix(e.velocity_x); mix(e.velocity_y); mix(e.altitude); mix(e.vertical_speed); mix(e.gravity);
    if (e.end_height) { mix(0x48454947); mix(e.end_height); }
    if (e.flame || e.delay_ticks >= 0) { mix(0x46495245); mix(e.flame); mix(e.delay_ticks); }
  }
  mix(w.town_state.size());
  for (const TownState& t : w.town_state) {
    mix(uint32_t(t.index)); mix(uint32_t(t.side)); mix(t.hall); mix(uint8_t(t.repair_mode)); mix(t.marked.size());
    for (uint32_t id : t.marked) mix(id);
  }
  mix(w.next_unit_tactic); mix(w.unit_tactics.size());
  for (const auto& [key, t] : w.unit_tactics) {
    mix(uint32_t(key.first)); mix(uint64_t(key.second)); mix(uint32_t(t.x)); mix(uint32_t(t.y));
    mix(t.scan_ticks); mix(t.wait_ticks); mix(t.path_ticks); mix(t.random); mix(uint8_t(t.state)); mix(t.merging); mix(t.lost); mix(t.urgent);
    mix(uint32_t(t.parent.first)); mix(uint64_t(t.parent.second)); mix(uint32_t(t.dest_x)); mix(uint32_t(t.dest_y)); mix(t.node);
    if (t.scenario_id >= 0) { mix(0x7363656e6172696fULL); mix(uint32_t(t.scenario_id)); }
    mix(t.members.size()); for (auto id : t.members) mix(id);
    mix(t.enemies.size()); for (auto enemy : t.enemies) { mix(uint32_t(enemy.first)); mix(uint64_t(enemy.second)); }
    mix(t.path.size()); for (auto [x, y] : t.path) { mix(uint32_t(x)); mix(uint32_t(y)); }
  }
  if (!w.tactic_attacked_by.empty()) {
    mix(0x61747461636b6564ULL); mix(w.tactic_attacked_by.size());
    for (const auto& [tactic, side] : w.tactic_attacked_by) {
      mix(uint32_t(tactic.first)); mix(uint32_t(tactic.second)); mix(uint32_t(side));
    }
  }
  mix(w.side_state.size());
  for (const SideState& s : w.side_state) {
    mix(uint32_t(s.selected_tactic));
    mix(s.selected_ids.size()); for (uint32_t id : s.selected_ids) mix(id);
    mix(uint32_t(s.money)); mix(s.queue.size());
    mix(s.enemy_mask);
    for (const QueueItem& q : s.queue) { mix(uint32_t(q.type)); mix(uint32_t(q.remaining)); mix(uint32_t(q.total)); mix(uint32_t(q.town)); mix(uint32_t(q.paid)); mix(q.plan_town); mix(q.plan_entry); mix(q.plan_generation);
      mix(q.started); mix(q.paused); mix(uint32_t(q.tile_x)); mix(uint32_t(q.tile_y)); mix(q.object); mix(uint32_t(q.work_rate)); mix(q.created_clock); mix(q.previous_type); }
    for (const auto& g : s.groups) { mix(g.size()); for (uint32_t id : g) mix(id); }
  }
  mix(w.visibility_brightness);
  mix(w.visibility.sides.size());
  for (const VisFile::Layer& l : w.visibility.sides) {
    mix(l.w); mix(l.h); mix(l.v.size()); for (uint8_t value : l.v) mix(value);
  }
  mix(script_.state_hash());
  for (int a = 0; a < 8; a++) for (int b = 0; b < 8; b++) mix(w.relation[a][b]);
  mix(w.outcome);
  for (uint8_t outcome : w.side_outcome) mix(outcome);
  if (mover_) mix(mover_->state_hash());
  return h;
}

std::unique_ptr<GameSim> GameSim::replay(World& fresh, std::shared_ptr<const RulesData> rules, const std::vector<LoggedCommand>& log,
                                         uint64_t until_tick, const std::string& scn_path, ReplayObserver before_commands, Modifications modifications) {
  uint64_t previous = 0;
  for (const auto& entry : log) {
    if (!entry.tick || entry.tick < previous || entry.tick > until_tick)
      throw std::invalid_argument("command log is unordered or outside replay horizon");
    previous = entry.tick;
  }
  auto sim = std::make_unique<GameSim>(std::move(rules), modifications);
  if (!scn_path.empty() && !sim->attach_script(scn_path)) throw std::invalid_argument("cannot load replay script");
  sim->init(fresh);
  size_t i = 0;
  for (uint64_t t = 1; t <= until_tick; t++) {
    if (before_commands) before_commands(t, fresh, *sim);
    while (i < log.size() && log[i].tick == t) sim->submit(log[i++].cmd);
    fresh.begin_tick();
    sim->tick(fresh);
  }
  return sim;
}

}  // namespace aztec::engine
