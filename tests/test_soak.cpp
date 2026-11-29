// Invented stress worlds and optional private campaign diagnostics. No reference process.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <string>
#include <vector>
#include "engine/sim/game_sim.hpp"
#include "engine/sim/sight.hpp"

using namespace aztec::engine;
using Clock = std::chrono::steady_clock;

static void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error(message);
}

static int number(const std::string& text, int limit) {
  size_t end = 0;
  const int value = std::stoi(text, &end);
  require(end == text.size() && value > 0 && value <= limit, "invalid numeric argument");
  return value;
}

static World synthetic(int variant) {
  World w;
  const int width = 40 + variant * 4, height = 40 + variant * 2;
  const size_t cells = size_t(width) * height;
  w.terrain.w = width; w.terrain.h = height; w.terrain.cells.resize(cells);
  w.resources = {width, height, std::vector<uint16_t>(cells, 0x8282)};
  w.side_state.resize(8);
  for (int side = 0; side < 2; ++side) {
    SideDef sd; sd.index = side; sd.only_comp = true;
    // Keep both producers available; technology branches have separate unit tests.
    for (int type = 0; type < 90; ++type)
      if (type != 0 && type != 11 && type != 12) sd.disabled.push_back(type);
    w.mission.sides.push_back(sd);
    TownDef town; town.index = side; town.side = side; town.type = 1;
    town.x = side ? 20 : 8; town.y = 8;
    w.mission.towns.push_back(town);
    w.side_state[size_t(side)].money = 4000;
    for (int other = 0; other < 8; ++other) w.relation[side][other] = side == other ? kFriend : kEnemy;
  }
  place_mission_objects(w);
  for (auto& hall : w.objects) hall.hp = 10000000;
  for (int side = 0; side < 2; ++side) {
    const auto& town = w.mission.towns[size_t(side)];
    for (int i = 0; i < 4 + variant; ++i) {
      Object o; o.id = uint32_t(w.objects.size() + 1); o.type = i ? 0 : 1;
      o.side = side; o.town = side; o.tactic = i ? -1 : 7;
      o.hp = i ? 0 : 10000000;
      o.teleport(tile_center_fixed(town.x + (side ? -1 : 1) * (4 + i % 3)),
                 tile_center_fixed(town.y + i / 3));
      w.objects.push_back(o);
    }
  }
  return w;
}

static void invented_sight(RulesData& rules) {
  auto sight = std::make_shared<SightData>();
  for (auto& day : sight->daylight)
    for (size_t tick = 0; tick < day.size(); ++tick) day[tick] = uint8_t(80 + tick % 73);
  for (int id = 64; id <= 71; ++id) {
    auto& bytes = sight->masks[id]; bytes.assign(404, 152);
    bytes[0] = bytes[2] = 20; bytes[1] = bytes[3] = 0;
    for (int y = 0; y < 20; ++y) for (int x = 0; x < 20; ++x)
      bytes[size_t(4 + y * 20 + x)] = uint8_t(std::min(152, (std::abs(x - 10) + std::abs(y - 10)) * 12));
  }
  rules.set_sight(sight);
}

static void run(World initial, std::shared_ptr<const RulesData> rules, const std::string& script,
                int mission, int ticks, bool private_data, const std::string& hashes_path) {
  World world = initial;
  GameSim sim(rules, Modifications::faithful());
  require(script.empty() || sim.attach_script(script), "cannot attach soak script");
  sim.init(world);
  uint64_t events = 0, ai_ticks = 0;
  sim.set_ai_observer([&](uint64_t, const AiEvent&) { ++events; });
  std::vector<uint64_t> hashes{sim.state_hash(world)};
  std::vector<double> timings;
  hashes.reserve(size_t(ticks) + 1); timings.reserve(size_t(ticks));
  size_t peak_objects = world.objects.size(), peak_effects = 0;
  int terminal_tick = 0;
  uint64_t trace = 14695981039346656037ull;
  std::vector<uint64_t> previous_elapsed(world.ai_towns.size());
  for (int tick = 1; tick <= ticks; ++tick) {
    // Exercise the serialized input path without pausing the simulation clock.
    if (tick == 100 || tick == 110) {
      Command command; command.type = Pct::PauseBuild; command.a = tick == 100 ? 1 : 0;
      sim.submit(command);
    }
    for (size_t town = 0; town < world.ai_towns.size(); ++town)
      previous_elapsed[town] = world.ai_towns[town].elapsed;
    const auto start = Clock::now();
    world.begin_tick(); sim.tick(world);
    timings.push_back(std::chrono::duration<double, std::milli>(Clock::now() - start).count());
    require(sim.tick_count() == uint64_t(tick) && world.tick == uint64_t(tick), "soak tick did not advance");
    bool ai_advanced = false;
    for (size_t town = 0; town < world.ai_towns.size(); ++town)
      ai_advanced |= world.ai_towns[town].elapsed != previous_elapsed[town];
    ai_ticks += ai_advanced;
    if (!terminal_tick && world.outcome != kRunning) terminal_tick = tick;
    peak_objects = std::max(peak_objects, world.objects.size());
    peak_effects = std::max(peak_effects, world.effects.size());
    hashes.push_back(sim.state_hash(world));
    trace = (trace ^ hashes.back()) * 1099511628211ull;
    if (tick % 3600 == 0)
      std::fprintf(stderr, "Soak case %d tick %d: %zu objects\n", mission, tick, world.objects.size());
  }
  require(ai_ticks > 0, "no computer town was active during soak");
  if (!private_data) require(events > 0, "synthetic AI issued no observed commands");
  std::vector<LoggedCommand> log;
  require(deserialize_log(serialize_log(sim.log()), log), "cannot deserialize soak commands");
  World replayed = initial;
  auto replay = GameSim::replay(replayed, rules, log, uint64_t(ticks), script,
      [&](uint64_t tick, const World& w, const GameSim& current) {
        require(current.state_hash(w) == hashes.at(size_t(tick - 1)),
                "replay divergence before tick " + std::to_string(tick));
      });
  require(replay->state_hash(replayed) == hashes.back(), "final replay divergence");
  if (!hashes_path.empty()) {
    std::ofstream output(hashes_path);
    for (size_t tick = 0; tick < hashes.size(); ++tick) output << tick << ' ' << std::hex << hashes[tick] << std::dec << '\n';
    output.close(); require(bool(output), "cannot write soak hashes");
  }
  const double mean = std::accumulate(timings.begin(), timings.end(), 0.0) / ticks;
  std::sort(timings.begin(), timings.end());
  auto percentile = [&](size_t percent) { return timings[(timings.size() - 1) * percent / 100]; };
  std::printf("{\"schema\":1,\"case\":%d,\"private_data\":%s,\"ticks\":%d,\"replayed_ticks\":%d,"
              "\"ai_ticks\":%llu,\"ai_events\":%llu,\"terminal_tick\":%d,\"peak_objects\":%zu,\"peak_effects\":%zu,"
              "\"mean_ms\":%.6f,\"p50_ms\":%.6f,\"p95_ms\":%.6f,\"p99_ms\":%.6f,\"max_ms\":%.6f,"
              "\"state_hash\":\"%016llx\",\"trace_hash\":\"%016llx\"}\n",
              mission, private_data ? "true" : "false", ticks, ticks,
              static_cast<unsigned long long>(ai_ticks), static_cast<unsigned long long>(events),
              terminal_tick, peak_objects, peak_effects, mean, percentile(50), percentile(95), percentile(99), timings.back(),
              static_cast<unsigned long long>(hashes.back()), static_cast<unsigned long long>(trace));
  std::fflush(stdout);
}

int main(int argc, char** argv) {
  try {
    int ticks = 240, mission = 0;
    std::string game, hashes_path;
    for (int i = 1; i < argc; ++i) {
      const std::string option = argv[i];
      require(i + 1 < argc, "soak option needs a value");
      const std::string value = argv[++i];
      if (option == "--ticks") ticks = number(value, 10000000);
      else if (option == "--mission") mission = number(value, 15);
      else if (option == "--game") game = value;
      else if (option == "--hashes") hashes_path = value;
      else throw std::runtime_error("unknown soak option: " + option);
    }
    require(hashes_path.empty() || mission != 0, "--hashes requires one --mission");
    auto rules = std::make_shared<RulesData>();
    require(rules->load_dir(AZTEC_TEST_RULES_DIR), "cannot load soak rules");
    GameData data;
    if (!game.empty()) {
      require(mission != 0, "private soak requires --mission");
      std::string error; require(data.open(game, error), error);
      require(rules->load_sight(data.root()), "cannot load private sight inputs");
      rules->load_audio(data.root());
      rules->load_combat_animations(find_file_ci(data.root() + "/Res", "Units.xbe"));
    } else invented_sight(*rules);
    for (int id = mission ? mission : 1; id <= (mission ? mission : 15); ++id) {
      World initial;
      std::string script;
      if (game.empty()) initial = synthetic(id);
      else {
        std::string error;
        require(load_world(data, std::to_string(id), initial, error), error);
        // Soak control: drive every non-neutral side with the clone planner,
        // including campaign sides normally controlled by a human.
        for (auto& side : initial.mission.sides) if (!side.neutral) side.only_comp = true;
        script = data.map_file(initial.mission.file_name, "scn");
        require(!script.empty(), "missing private mission script");
      }
      run(std::move(initial), rules, script, id, ticks, !game.empty(), hashes_path);
    }
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "soak: %s\n", error.what()); return 1;
  }
}
