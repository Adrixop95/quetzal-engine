// Deterministic game simulation: fixed 12 Hz, fixed-point state, command driven.
// See docs/engine_rules_status.md for which rules are verified against the original and which are placeholders.
#pragma once
#include <memory>
#include <map>
#include <functional>
#include <string>
#include <vector>
#include "engine/sim/commands.hpp"
#include "engine/sim/ai_trace.hpp"
#include "engine/sim/modifications.hpp"
#include "engine/sim/path/mover.hpp"
#include "engine/sim/rules.hpp"
#include "engine/sim/random.hpp"
#include "engine/sim/pool_order.hpp"
#include "engine/sim/script_runner.hpp"
#include "engine/sim/simulation.hpp"

namespace aztec::engine {

enum class Order : uint8_t { Idle = 0, Move = 1, Attack = 2, AttackMove = 3, Follow = 4 };

// Extra animation state used for buildings under construction (anim_state values 0..5 are data::AnimState).
constexpr int kAnimConstruct = 6;

struct MenuItem {
  int type = 0;
  bool construct = false;     // original build-tree map flag; also controls uniqueness
  bool place = false;         // UI placement for every non-upgrade structure
  int price = 0, time = 0;    // time is the undamaged duration in ticks
  int work_rate = 0;           // integer work per tick, frozen at production start
  bool enabled = false;       // prerequisites, uniqueness and DisabledID; payment is checked at start
  const char* why_not = "";
};

struct PlacementCell {
  int x = 0, y = 0;
  const char* blocked = nullptr; // null = valid; static English reason otherwise
};

class GameSim : public Simulation {
 public:
  explicit GameSim(std::shared_ptr<const RulesData> rules, Modifications modifications = Modifications::faithful());
  Modifications modifications() const { return modifications_; }
  Modifications initial_modifications() const { return initial_modifications_; }
  void init(World& w) override;
  void tick(World& w) override;

  // Queues a command for the next tick (all clients submit the same commands in the same order in lockstep play).
  void submit(Command c) { pending_.push_back(std::move(c)); }
  bool paused() const { return paused_; }
  const std::vector<Command>& pending_commands() const { return pending_; }
  bool has_pending_commands() const { return !pending_.empty(); }
  uint64_t tick_count() const { return tick_; }
  uint32_t random_state() const { return random_; }
  const std::vector<LoggedCommand>& log() const { return log_; }
  // Hash contract 2: future-affecting mutable state, given identical rules/sight inputs.
  // Excludes local selection, camera, playback and diagnostics. Includes simulation sound choices and queued commands.
  uint64_t state_hash(const World& w) const;

  // Synchronous, read-only diagnostics. Events occur inside the tick, before death handling.
  using CombatObserver = std::function<void(uint64_t, const char*, const Effect&, uint32_t, int, int)>;
  void set_combat_observer(CombatObserver observer) { combat_observer_ = std::move(observer); }
  // Accepted planner commands and computer-town production payment starts.
  // Town identity is the mission vector index, not TownDef::index.
  using AiObserver = std::function<void(uint64_t, const AiEvent&)>;
  void set_ai_observer(AiObserver observer) { ai_observer_ = std::move(observer); }

  // Queries for the UI.
  std::vector<MenuItem> menu(const World& w, int side, int town = -1) const;
  int production_refund(const World& w, const QueueItem& item) const;
  bool can_place(const World& w, int side, int type, int tx, int ty, const char** why = nullptr, const QueueItem* reservation = nullptr, int town = -1) const;
  std::vector<PlacementCell> placement_cells(const World& w, int side, int type, int tx, int ty,
      int town = -1, const QueueItem* reservation = nullptr) const;
  const RulesData& rules() const { return *rules_; }
  // Read-only playthrough diagnostics, excluded from state hashes and saves.
  uint64_t path_failures(const Object& o) const {
    return mover_ && o.mover >= 0 ? mover_->agents().at(size_t(o.mover)).path_failures : 0;
  }
  int64_t income_total(int side) const { return side >= 0 && side < 8 ? income_total_[side] : 0; }
  // Bounding rectangle of occupied tiles; use occupies() for the actual shape.
  static void footprint(const TypeRules& r, int tx, int ty, int& x0, int& y0, int& x1, int& y1);

  static bool occupies(const TypeRules& r, int tx, int ty, int x, int y);

  // Mission script (.scn). Triggers run once per tick before orders.
  bool attach_script(const std::string& scn_path) { return script_.load(scn_path); }
  const ScriptRunner& script() const { return script_; }
  // Used by the script runner (tactic orders).
  void script_join(World& w, const std::vector<uint32_t>& source, const std::vector<uint32_t>& target);
  void script_order(World& w, const std::vector<uint32_t>& ids, int px, int py, bool attack_move);
  void script_join(World& w, const std::vector<uint32_t>& ids, uint32_t target);
  void script_stop(World& w, const std::vector<uint32_t>& ids);
  void script_kill(World& w, uint32_t id);
  void transfer_town(World& w, int town, int recipient);
  void transfer_objects(World& w, const std::vector<uint32_t>& ids, int recipient);
  void script_gift_group(World& w, const std::vector<uint32_t>& ids, int recipient, int group, int scenario);
  // Debug/editor helper (not a lockstep command): moves an object and its movement agent instantly.
  bool activate_vessel(World& w, int scenario, ObjectSource source, bool enabled = true);
  void teleport(World& w, uint32_t id, int px, int py);

  // Throws std::invalid_argument for unordered, zero-tick or out-of-horizon logs.
  // Re-runs a logged game from a fresh world (snapshot restore = deterministic replay). The world must be freshly loaded.
  // Called at tick t before begin_tick and command submission: state after t-1, including tick 1's initial state.
  using ReplayObserver = std::function<void(uint64_t, const World&, const GameSim&)>;
  static std::unique_ptr<GameSim> replay(World& fresh, std::shared_ptr<const RulesData> rules,
                                         const std::vector<LoggedCommand>& log, uint64_t until_tick,
                                         const std::string& scn_path = "", ReplayObserver before_commands = {}, Modifications modifications = Modifications::faithful());

 private:
  void damage_object(World& w, Object& target, int damage, const Effect& hit);
  void impact_weapon(World& w, int weapon, const Effect& hit);
  CombatObserver combat_observer_;
  AiObserver ai_observer_;
  uint64_t next_trace_id_ = 0;
  void trace_combat(const char* event, const Effect& e, uint32_t victim = 0, int before = 0, int after = 0) const {
    if (combat_observer_) combat_observer_(tick_, event, e, victim, before, after);
  }
  void apply(World& w, const Command& c);
  void economy(World& w);
  int training_producer(const World& w, int town, int type) const;
  int training_capacity(const World& w, int town, int producer) const;
  void maintain_town_marks(World& w);
  void service_towns(World& w);
  void change_town_owner(World& w, int town, int recipient, bool captured);
  void capture_towns(World& w);
  void service_facilities(World& w);
  bool mark_eligible(const Object& o, const TownState& town) const;
  void run_orders(World& w);
  void finish_attack(Object& o);
  void record_hit(World& w, Object& target, uint32_t source);
  void transport_tick(World& w);
  void ferry_follow(World& w, const std::vector<uint32_t>& ids, int side, Object& ferry);
  void unload(World& w, Object& vessel, int tx, int ty);
  void follow_tactics(World& w);
  void refresh_tactics(World& w);
  void think_tactics(World& w);
  void move_tactic(World& w, const std::vector<uint32_t>& ids, int x, int y);
  void member_step(World& w, Object& o, int x, int y, bool combat);
  void merge_tactic(World& w, TacticKey source);
  void path_tactic(UnitTactic& t, const Object& leader, int x, int y);
  bool advance_aircraft(Object& object, path::Vec2 goal, bool attacking, int range = 0);
  void run_tower(World& world, Object& tower);
  void tower_presentation(World& world, Object& tower);
  void advance_effects(World& w, bool projectiles);
  void advance_attack(World& w, Object& source);
  void fire(World& w, const Object& source, Object& target, int damage);
  void fire_weapon(World& w, const WeaponRules& weapon, const Object& source, Object& target, int damage);
  void apply_blast(World& w, const Effect& effect);
  void decoration(World& w, int anim, int slot, Fixed x, Fixed y, int height, int side, uint32_t source = 0);
  void sync_movement(World& w);
  void update_animation_state(World& w);
  void update_fog(World& w);
  void choose_scene_sounds(World& w);
  void combat_sound(World& w, int set, const Object& source, int volume_offset = 0);
  std::map<uint64_t, SoundChoice> sound_loops_;
  void run_ai(World& w);   // sim/ai.cpp
  void kill(World& w, Object& o);
  void retire(World& w, Object& o) { o.removed = true; object_order_.erase(uint32_t(&o - w.objects.data()) + 1); }
  uint32_t spawn(World& w, int type, int side, int px, int py, int hp, bool constructing);
  void attach_agent(Object& o);
  bool menu_ok(const World& w, int side, const BuildItem& it, int town, const char** why, const QueueItem* reservation = nullptr, bool admission = false) const;
  const Object* nearest_enemy(const World& w, const Object& o, bool fire_only = false) const;
  int town_index(const World& w, int side) const;
  int producing_town(const World& w, int side, const std::vector<uint32_t>& ids) const;
  const Object* town_hall(const World& w, int town) const;
  int upgrade_level(int race, int type) const;
  void cancel_production(World& w, SideState& side, size_t index);
  void block_footprint(const TypeRules& r, int tx, int ty, int delta);
  bool start_structure(World& w, int side, QueueItem& item);
  void initialize_gold(const World& w, Object& object);
  void initialize_repair(const World& w, Object& object, int clock = -1);
  bool automatic_site(const World& w, int side, int type, int tx, int ty, int town, const Object* hall = nullptr) const;
  std::vector<PlacementCell> placement_cells_at_hall(const World& w, int side, int type, int tx, int ty,
      int town, const QueueItem* reservation, const Object* hall) const;
  uint32_t next_rand() { return msvc_rand(random_); }

  std::shared_ptr<const RulesData> rules_;
  path::NavGrid nav_;
  path::RouteCache route_cache_; // Derived queries only; excluded from simulation hashes and saves.
  std::unique_ptr<path::MoveSystem> mover_;
  Modifications modifications_, initial_modifications_;
  ScriptRunner script_;
  std::vector<Command> pending_;
  std::vector<LoggedCommand> log_;
  bool paused_ = false;
  PoolOrder object_order_;
  uint32_t random_ = 0; // SP/campaign mission-load seed; never reseed a zero state during draws
  uint32_t spawn_counter_ = 0;
  uint64_t tick_ = 0;
  int64_t income_total_[8] = {};
};

constexpr int kCorpseTicks = 480;   // placeholder: a corpse stays 40 s

}  // namespace aztec::engine
