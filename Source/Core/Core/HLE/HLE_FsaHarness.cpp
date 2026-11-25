// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/HLE/HLE_FsaHarness.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include <picojson.h>

#include "Core/Core.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"

// Spec file (one directive per line, '#' comments; numbers in hex unless noted):
//   out DIR                 run directory: sync.jsonl, state.jsonl (and inputs.jsonl when recording)
//   inputs FILE             replay this inputs file (docs/HARNESS.md format); without it: record
//   script FILE             run this input script (fsaport docs/HARNESS.md "Scripted input"); its
//                           input is recorded to inputs.jsonl; ticks are relative to the anchors
//   logreads                print "[fsa-harness] read N" to stderr at every read (to place
//                           Dolphin's own messages, e.g. invalid accesses, at a read)
//   tick N                  (decimal) tick sync points every N reads (default 60, as the port)
//   shot N                  (decimal) save a screenshot at read N (user dir ScreenShots/, as nNNNNNN)
//   stop N                  (decimal) after read N-1: close the streams and raise SIGTERM
//   hook ADDR               the instruction after `bl PADRead` in JUTGamePad::read
//   stagehook ADDR          GameRoot_8049EF20::createModeScreen_80135020's entry: applies a
//                           script's "seed_on_stage" when r4 (the mode) is 7
//   pads ADDR               JUTGamePad::mPadStatus (4 x 12-byte PADStatus)
//   scene_mode PATH | scene_stage PATH | scene_level PATH     (s32; mode is -1 when PATH is null)
//   watch NAME TYPE GUARD PATH  like global, written under "watch" (not in the port's records)
//   settable NAME TYPE PATH  a field a script's `set` step may write (not dumped)
//   global NAME TYPE GUARD PATH                                (GUARD: a PATH that must be non-null, or -)
//   actors PATH ARRAY_OFF END_OFF    PATH -> the actor manager; mActors at ARRAY_OFF, mActorEnd at END_OFF
//   afield NAME TYPE OFF
//   players PATH ARRAY_OFF COUNT     PATH -> the player manager; mPlayers[COUNT] at ARRAY_OFF
//   pfield NAME TYPE OFF
// PATH: comma-separated; first a hex address, then `*` (load a u32 pointer; null -> no value)
// or `+X` (add hex X). TYPE: s8 u8 s16 u16 s32 u32 f32 bool vec3 box2 id4.

namespace HLE_FsaHarness
{
namespace
{
struct Step
{
  bool deref;
  u32 off;
};
using Path = std::vector<Step>;

struct Field
{
  std::string name;
  std::string type;
  Path guard;  // empty: none
  Path path;   // for actor/player fields: one +OFF step
};

struct Spec
{
  bool loaded = false;
  bool on = false;
  std::string out;
  std::string inputs;
  std::string script;
  long long stop = -1;
  std::vector<u32> shots;
  u32 tick = 60;
  bool logreads = false;
  u32 hook = 0;
  u32 stagehook = 0;  // GameRoot_8049EF20::createModeScreen_80135020 entry (seed_on_stage)
  u32 pads = 0;
  Path scene[3];
  std::vector<Field> globals;
  std::vector<Field> settables;  // `set`-only fields, not in the state stream
  std::vector<Field> watches;    // extra fields under "watch" (Dolphin-side, for localising)
  bool have_actors = false;
  Path actors;
  u32 actor_array = 0, actor_end = 0;
  std::vector<Field> afields;
  bool have_players = false;
  Path players;
  u32 player_array = 0, player_count = 4;
  std::vector<Field> pfields;
};

Spec s_spec;
FILE* s_sync = nullptr;
FILE* s_state = nullptr;
FILE* s_rec = nullptr;
bool s_replay = false;
bool s_stopped = false;
u32 s_reads = 0;
// Replay data: per read, 4 pads of {connected, button, sx, sy, cx, cy, tl, tr}.
std::vector<std::array<std::array<s32, 8>, 4>> s_inputs;
bool s_end_reported = false;
s32 s_scene[3];
bool s_have_scene = false;

Path ParsePath(const std::string& text)
{
  Path p;
  std::stringstream ss(text);
  std::string tok;
  bool first = true;
  while (std::getline(ss, tok, ','))
  {
    if (first)
    {
      p.push_back({false, (u32)strtoul(tok.c_str(), nullptr, 16)});
      first = false;
    }
    else if (tok == "*")
      p.push_back({true, 0});
    else if (!tok.empty() && tok[0] == '+')
      p.push_back({false, (u32)strtoul(tok.c_str() + 1, nullptr, 16)});
  }
  return p;
}

void LoadInputs(const std::string& path)
{
  std::ifstream in(path);
  std::string line;
  while (std::getline(in, line))
  {
    picojson::value v;
    if (!picojson::parse(v, line).empty() || !v.is<picojson::object>())
      continue;
    const auto& o = v.get<picojson::object>();
    auto ni = o.find("n");
    if (ni == o.end() || !ni->second.is<double>())
      continue;
    const size_t n = (size_t)ni->second.get<double>();
    if (n >= s_inputs.size())
    {
      std::array<std::array<s32, 8>, 4> neutral{};
      neutral[0][0] = 1;  // a gap: port 0 connected and neutral, the others unplugged
      s_inputs.resize(n + 1, neutral);
    }
    auto& e = s_inputs[n];
    e = {};
    e[0][0] = 1;  // left out of a short array: port 0 connected, 1-3 unplugged
    auto pi = o.find("pads");
    if (pi == o.end() || !pi->second.is<picojson::array>())
      continue;
    const auto& pads = pi->second.get<picojson::array>();
    for (size_t i = 0; i < 4 && i < pads.size(); i++)
    {
      e[i] = {};
      if (!pads[i].is<picojson::array>())
        continue;  // null: unplugged
      const auto& a = pads[i].get<picojson::array>();
      e[i][0] = 1;
      for (size_t k = 0; k < 7 && k < a.size(); k++)
        e[i][k + 1] = a[k].is<double>() ? (s32)a[k].get<double>() : 0;
    }
  }
}

// --- input script (fsaport docs/HARNESS.md "Scripted input", platform/harness.cpp) ---
enum StepKind
{
  kWait,
  kWaitReads,
  kPress,
  kHold,
  kStick,
  kEnd,
  kSet  // Dolphin-side extension (not in the port's interpreter yet): write globals, zero reads
};
struct Term
{
  int key;                    // -1 mode, -2 stage, -3 level, else an index into s_spec.globals
  std::vector<double> vals;   // NaN = null
};
struct ScriptStep
{
  int kind = kEnd;
  u16 buttons = 0;
  u32 every = 1;
  u32 reads = 0;
  s8 sx = 0, sy = 0;
  long long timeout = -1;
  bool has_cond = false;
  std::vector<Term> cond;
  std::vector<std::pair<int, double>> sets;  // kSet: global index, value
};
std::vector<ScriptStep> s_steps;
bool s_script = false;
// "seed_on_stage": applied to gGameRoot_8053AAF8->mRandom.seed at the next createModeScreen(7).
bool s_seed_armed = false;
u32 s_seed_on_stage = 0;
constexpr int kSetSeedOnStage = -100;
bool s_script_done = false;
bool s_step_active = false;
size_t s_step = 0;
u32 s_step_start = 0;
u32 s_anchor = 0;

bool ScriptFail(const std::string& why)
{
  fprintf(stderr, "[fsa-harness] script: %s\n", why.c_str());
  return false;
}

bool LoadScript(const std::string& path)
{
  std::ifstream in(path);
  std::stringstream text;
  text << in.rdbuf();
  picojson::value doc;
  const std::string err = picojson::parse(doc, text.str());
  if (!err.empty())
    return ScriptFail(path + ": " + err);
  if (!doc.is<picojson::object>())
    return ScriptFail("need {\"version\":1,\"steps\":[...]}");
  const auto& top = doc.get<picojson::object>();
  for (const auto& [k, v] : top)
    if (k != "version" && k != "steps" && k != "comment")
      return ScriptFail("unexpected top-level key " + k);
  auto ver = top.find("version");
  auto steps = top.find("steps");
  if (ver == top.end() || !ver->second.is<double>() || ver->second.get<double>() != 1 ||
      steps == top.end() || !steps->second.is<picojson::array>())
    return ScriptFail("need {\"version\":1,\"steps\":[...]}");
  static const std::pair<const char*, u16> kButtons[] = {
      {"LEFT", 0x1}, {"RIGHT", 0x2}, {"DOWN", 0x4}, {"UP", 0x8}, {"Z", 0x10}, {"R", 0x20},
      {"L", 0x40}, {"A", 0x100}, {"B", 0x200}, {"X", 0x400}, {"Y", 0x800}, {"START", 0x1000}};
  static const char* kKinds[] = {"wait", "wait_reads", "press", "hold", "stick", "end", "set"};
  const std::map<std::string, std::vector<std::string>> allowed = {
      {"wait", {"wait"}},          {"wait_reads", {"wait_reads"}},
      {"press", {"press", "every", "until"}}, {"hold", {"hold", "reads"}},
      {"stick", {"stick", "reads", "buttons"}}, {"end", {"end"}}, {"set", {"set"}}};
  std::map<std::string, int> keys = {{"mode", -1},
                                     {"stage", -2},
                                     {"level", -3},
                                     {"gGameRoot_8053AAF8->field_0x4c", -1},
                                     {"lbl_80529DEC.mStage_0x118", -2},
                                     {"lbl_80529DEC.mLevel_0x11c", -3}};
  for (size_t g = 0; g < s_spec.globals.size(); g++)
    keys.emplace(s_spec.globals[g].name, (int)g);
  const auto& arr = steps->second.get<picojson::array>();
  for (size_t i = 0; i < arr.size(); i++)
  {
    const std::string at = "step " + std::to_string(i) + ": ";
    if (!arr[i].is<picojson::object>())
      return ScriptFail(at + "not an object");
    const auto& o = arr[i].get<picojson::object>();
    std::string kind;
    int nkinds = 0;
    for (int k = 0; k < 7; k++)
    {
      if (o.count(kKinds[k]))
      {
        kind = kKinds[k];
        nkinds++;
      }
    }
    if (nkinds != 1)
      return ScriptFail(at + "needs exactly one of wait wait_reads press hold stick end set");
    const auto& ok = allowed.at(kind);
    for (const auto& [k, v] : o)
      if (k != "timeout" && k != "comment" && std::find(ok.begin(), ok.end(), k) == ok.end())
        return ScriptFail(at + "unexpected key " + k + " in a " + kind + " step");
    auto integer = [&](const char* key, long long lo, long long hi, long long def,
                       long long* out) {
      auto it = o.find(key);
      if (it == o.end())
      {
        *out = def;
        return true;
      }
      if (!it->second.is<double>())
        return ScriptFail(at + key + " must be an integer");
      const double d = it->second.get<double>();
      if (d != (double)(long long)d || d < lo || d > hi)
        return ScriptFail(at + key + " must be an integer in range");
      *out = (long long)d;
      return true;
    };
    auto buttons = [&](const char* key, u16* out) {
      *out = 0;
      auto it = o.find(key);
      if (it == o.end())
        return true;
      if (!it->second.is<picojson::array>())
        return ScriptFail(at + "buttons are a list of names");
      for (const auto& b : it->second.get<picojson::array>())
      {
        std::string name = b.to_str();
        for (char& c : name)
          c = (char)toupper((unsigned char)c);
        u16 bit = 0;
        for (const auto& [bn, bv] : kButtons)
          if (name == bn)
            bit = bv;
        if (!bit)
          return ScriptFail(at + "unknown button " + name);
        *out |= bit;
      }
      return true;
    };
    auto cond = [&](const char* key, ScriptStep* st) {
      auto it = o.find(key);
      if (it == o.end())
        return true;
      if (!it->second.is<picojson::object>())
        return ScriptFail(at + "a condition is an object");
      st->has_cond = true;
      for (const auto& [k, v] : it->second.get<picojson::object>())
      {
        auto kk = keys.find(k);
        if (kk == keys.end())
          return ScriptFail(at + "unknown condition key " + k);
        Term t;
        t.key = kk->second;
        std::vector<picojson::value> vals;
        if (v.is<picojson::array>())
          vals = v.get<picojson::array>();
        else
          vals.push_back(v);
        for (const auto& x : vals)
        {
          if (x.is<picojson::null>())
            t.vals.push_back(std::nan(""));
          else if (x.is<bool>())
            t.vals.push_back(x.get<bool>() ? 1 : 0);
          else if (x.is<double>())
            t.vals.push_back(x.get<double>());
          else
            return ScriptFail(at + "condition values are numbers, booleans or null");
        }
        st->cond.push_back(t);
      }
      return true;
    };
    ScriptStep st;
    st.kind = (int)(std::find(std::begin(kKinds), std::end(kKinds), kind) - std::begin(kKinds));
    long long v;
    if (!integer("timeout", 0, 1LL << 31, -1, &st.timeout))
      return false;
    if (kind == "wait" && !cond("wait", &st))
      return false;
    if (kind == "wait_reads")
    {
      if (!integer("wait_reads", 0, 1LL << 31, 0, &v))
        return false;
      st.reads = (u32)v;
    }
    if (kind == "press")
    {
      if (!buttons("press", &st.buttons) || !integer("every", 2, 1LL << 31, 30, &v) ||
          !cond("until", &st))
        return false;
      st.every = (u32)v;
    }
    if (kind == "hold")
    {
      if (!buttons("hold", &st.buttons) || !integer("reads", 0, 1LL << 31, 0, &v))
        return false;
      st.reads = (u32)v;
    }
    if (kind == "stick")
    {
      auto it = o.find("stick");
      if (!it->second.is<picojson::array>() || it->second.get<picojson::array>().size() != 2)
        return ScriptFail(at + "stick is [x, y]");
      const auto& xy = it->second.get<picojson::array>();
      for (int k = 0; k < 2; k++)
      {
        if (!xy[k].is<double>() || xy[k].get<double>() < -128 || xy[k].get<double>() > 127 ||
            xy[k].get<double>() != (double)(int)xy[k].get<double>())
          return ScriptFail(at + "stick values are integers in -128..127");
      }
      st.sx = (s8)xy[0].get<double>();
      st.sy = (s8)xy[1].get<double>();
      if (!integer("reads", 0, 1LL << 31, 0, &v) || !buttons("buttons", &st.buttons))
        return false;
      st.reads = (u32)v;
    }
    if (kind == "set")
    {
      const auto& sv = o.at("set");
      if (!sv.is<picojson::object>())
        return ScriptFail(at + "set is an object of global = number");
      for (const auto& [gname, gval] : sv.get<picojson::object>())
      {
        // Globals by index, settables after them; the port's aliases; seed_on_stage.
        static const std::map<std::string, std::string> kSetAliases = {
            {"stage", "lbl_80529DEC.mStage_0x118"},
            {"level", "lbl_80529DEC.mLevel_0x11c"},
            {"seed", "gGameRoot_8053AAF8->mRandom.seed"}};
        const auto alias = kSetAliases.find(gname);
        const std::string key = alias != kSetAliases.end() ? alias->second : gname;
        int g = -1;
        if (key == "seed_on_stage")
        {
          if (!s_spec.stagehook)
            return ScriptFail(at + "seed_on_stage needs a stagehook in the spec");
          g = kSetSeedOnStage;
        }
        for (size_t q = 0; g == -1 && q < s_spec.globals.size(); q++)
          if (s_spec.globals[q].name == key)
            g = (int)q;
        for (size_t q = 0; g == -1 && q < s_spec.settables.size(); q++)
          if (s_spec.settables[q].name == key)
            g = (int)(s_spec.globals.size() + q);
        if (g == -1 || !gval.is<double>())
          return ScriptFail(at + "set: unknown global or non-number for " + gname);
        st.sets.emplace_back(g, gval.get<double>());
      }
    }
    s_steps.push_back(st);
  }
  return true;
}

void LoadSpec()
{
  s_spec.loaded = true;
  const char* path = getenv("FSA_HARNESS");
  if (!path || !*path)
    return;
  std::ifstream in(path);
  if (!in)
  {
    fprintf(stderr, "[fsa-harness] cannot read spec %s\n", path);
    return;
  }
  std::string line;
  while (std::getline(in, line))
  {
    std::istringstream ss(line);
    std::string cmd;
    ss >> cmd;
    if (cmd.empty() || cmd[0] == '#')
      continue;
    auto hex = [&] {
      std::string t;
      ss >> t;
      return (u32)strtoul(t.c_str(), nullptr, 16);
    };
    auto word = [&] {
      std::string t;
      ss >> t;
      return t;
    };
    if (cmd == "out")
      s_spec.out = word();
    else if (cmd == "inputs")
      s_spec.inputs = word();
    else if (cmd == "script")
      s_spec.script = word();
    else if (cmd == "logreads")
      s_spec.logreads = true;
    else if (cmd == "tick")
      s_spec.tick = std::max(1, atoi(word().c_str()));
    else if (cmd == "shot")
      s_spec.shots.push_back((u32)atoll(word().c_str()));
    else if (cmd == "stop")
      s_spec.stop = atoll(word().c_str());
    else if (cmd == "stagehook")
      s_spec.stagehook = hex();
    else if (cmd == "hook")
      s_spec.hook = hex();
    else if (cmd == "pads")
      s_spec.pads = hex();
    else if (cmd == "scene_mode")
      s_spec.scene[0] = ParsePath(word());
    else if (cmd == "scene_stage")
      s_spec.scene[1] = ParsePath(word());
    else if (cmd == "scene_level")
      s_spec.scene[2] = ParsePath(word());
    else if (cmd == "global")
    {
      Field f;
      f.name = word();
      f.type = word();
      std::string g = word();
      if (g != "-")
        f.guard = ParsePath(g);
      f.path = ParsePath(word());
      s_spec.globals.push_back(f);
    }
    else if (cmd == "watch")
    {
      Field f;
      f.name = word();
      f.type = word();
      std::string g = word();
      if (g != "-")
        f.guard = ParsePath(g);
      f.path = ParsePath(word());
      s_spec.watches.push_back(f);
    }
    else if (cmd == "settable")
    {
      Field f;
      f.name = word();
      f.type = word();
      f.path = ParsePath(word());
      s_spec.settables.push_back(f);
    }
    else if (cmd == "actors")
    {
      s_spec.have_actors = true;
      s_spec.actors = ParsePath(word());
      s_spec.actor_array = hex();
      s_spec.actor_end = hex();
    }
    else if (cmd == "players")
    {
      s_spec.have_players = true;
      s_spec.players = ParsePath(word());
      s_spec.player_array = hex();
      s_spec.player_count = hex();
    }
    else if (cmd == "afield" || cmd == "pfield")
    {
      Field f;
      f.name = word();
      f.type = word();
      f.path = {{false, hex()}};
      (cmd == "afield" ? s_spec.afields : s_spec.pfields).push_back(f);
    }
  }
  if (!s_spec.hook || !s_spec.pads || s_spec.out.empty())
  {
    fprintf(stderr, "[fsa-harness] spec %s lacks hook/pads/out\n", path);
    return;
  }
  s_spec.on = true;
  s_sync = fopen((s_spec.out + "/sync.jsonl").c_str(), "w");
  s_state = fopen((s_spec.out + "/state.jsonl").c_str(), "w");
  s_script = !s_spec.script.empty();
  s_replay = !s_script && !s_spec.inputs.empty();
  if (s_script && !LoadScript(s_spec.script))
  {
    // A bad script is an error at load, as in the port: no run.
    s_spec.on = false;
    fclose(s_sync);
    fclose(s_state);
    s_sync = s_state = nullptr;
    raise(SIGTERM);
    return;
  }
  if (s_replay)
    LoadInputs(s_spec.inputs);
  else
    s_rec = fopen((s_spec.out + "/inputs.jsonl").c_str(), "w");
  if (s_sync)
  {
    fprintf(s_sync,
            "{\"sync\":\"start\",\"n\":0,\"lockstep\":true,\"record\":%s,\"replay\":%s,\"script\":%s,"
            "\"emu\":\"dolphin\"}\n",
            s_replay ? "false" : "true", s_replay ? "true" : "false", s_script ? "true" : "false");
    fflush(s_sync);
  }
  fprintf(stderr, "[fsa-harness] on: hook %08X pads %08X out %s %s (%zu reads, %zu steps)\n",
          s_spec.hook, s_spec.pads, s_spec.out.c_str(),
          s_script ? "script" : s_replay ? "replay" : "record", s_inputs.size(), s_steps.size());
}

// --- emulated memory (big-endian, effective addresses; nothing outside RAM is read) ---
template <typename T>
std::optional<T> Rd(const Core::CPUThreadGuard& guard, u32 addr)
{
  if (!PowerPC::MMU::HostIsRAMAddress(guard, addr) ||
      !PowerPC::MMU::HostIsRAMAddress(guard, addr + sizeof(T) - 1))
    return std::nullopt;
  auto r = PowerPC::MMU::HostTryRead<T>(guard, addr);
  if (!r)
    return std::nullopt;
  return r->value;
}

// The address PATH names, or nullopt when a pointer on the way is null / not RAM.
std::optional<u32> Eval(const Core::CPUThreadGuard& guard, const Path& p)
{
  if (p.empty())
    return std::nullopt;
  u32 a = 0;
  for (const Step& s : p)
  {
    if (s.deref)
    {
      auto v = Rd<u32>(guard, a);
      if (!v || *v == 0)
        return std::nullopt;
      a = *v;
    }
    else
    {
      a += s.off;
    }
  }
  return a;
}

// --- JSON as harness_state.cpp writes it ---
void F32(std::string& o, float v)
{
  char t[32];
  if (v != v)
    snprintf(t, sizeof(t), "\"nan\"");
  else if (v > 3.4e38f || v < -3.4e38f)
    snprintf(t, sizeof(t), v > 0 ? "\"inf\"" : "\"-inf\"");
  else
    snprintf(t, sizeof(t), "%.9g", (double)v);
  o += t;
}

void Value(std::string& o, const Core::CPUThreadGuard& guard, const std::string& type, u32 a)
{
  char t[32];
  auto put_i = [&](long long v) {
    snprintf(t, sizeof(t), "%lld", v);
    o += t;
  };
  auto bad = [&] { o += "null"; };
  if (type == "s8")
  {
    auto v = Rd<s8>(guard, a);
    v ? put_i(*v) : bad();
  }
  else if (type == "u8")
  {
    auto v = Rd<u8>(guard, a);
    v ? put_i(*v) : bad();
  }
  else if (type == "s16")
  {
    auto v = Rd<s16>(guard, a);
    v ? put_i(*v) : bad();
  }
  else if (type == "u16")
  {
    auto v = Rd<u16>(guard, a);
    v ? put_i(*v) : bad();
  }
  else if (type == "s32")
  {
    auto v = Rd<s32>(guard, a);
    v ? put_i(*v) : bad();
  }
  else if (type == "u32")
  {
    auto v = Rd<u32>(guard, a);
    v ? put_i(*v) : bad();
  }
  else if (type == "bool")
  {
    auto v = Rd<u8>(guard, a);
    if (v)
      o += *v ? "true" : "false";
    else
      bad();
  }
  else if (type == "f32")
  {
    auto v = Rd<float>(guard, a);
    v ? F32(o, *v) : bad();
  }
  else if (type == "vec3" || type == "box2")
  {
    const int count = type == "vec3" ? 3 : 4;
    o += "[";
    for (int k = 0; k < count; k++)
    {
      if (k)
        o += ",";
      auto v = Rd<float>(guard, a + 4 * k);
      v ? F32(o, *v) : bad();
    }
    o += "]";
  }
  else if (type == "id4")
  {
    auto v = Rd<u32>(guard, a);
    if (!v)
      return bad();
    char s[5];
    for (int k = 0; k < 4; k++)
    {
      char c = (char)(*v >> (24 - 8 * k));
      s[k] = (c >= 0x20 && c < 0x7F && c != '"' && c != '\\') ? c : '?';
    }
    s[4] = 0;
    o += "\"";
    o += s;
    o += "\"";
  }
  else
  {
    bad();
  }
}

void Object(std::string& o, const Core::CPUThreadGuard& guard, const std::vector<Field>& fields,
            u32 base)
{
  o += "{";
  for (size_t k = 0; k < fields.size(); k++)
  {
    if (k)
      o += ",";
    o += "\"" + fields[k].name + "\":";
    Value(o, guard, fields[k].type, base + fields[k].path[0].off);
  }
  o += "}";
}

void EmitState(const Core::CPUThreadGuard& guard, const char* kind, u32 n)
{
  if (!s_state)
    return;
  std::string o;
  o.reserve(64 * 1024);
  o += "{\"n\":" + std::to_string(n) + ",\"sync\":\"" + kind + "\",\"globals\":{";
  for (size_t k = 0; k < s_spec.globals.size(); k++)
  {
    const Field& f = s_spec.globals[k];
    if (k)
      o += ",";
    o += "\"" + f.name + "\":";
    if (!f.guard.empty() && !Eval(guard, f.guard))
    {
      o += "null";
      continue;
    }
    auto a = Eval(guard, f.path);
    if (!a)
      o += "null";
    else
      Value(o, guard, f.type, *a);
  }
  o += "}";
  if (s_spec.have_actors)
  {
    o += ",\"actors\":";
    auto mgr = Eval(guard, s_spec.actors);
    if (!mgr)
    {
      o += "null";
    }
    else
    {
      o += "[";
      const s32 end = Rd<s32>(guard, *mgr + s_spec.actor_end).value_or(0);
      bool first = true;
      for (s32 i = 0; i < end && i < 0x1000; i++)
      {
        const u32 a = Rd<u32>(guard, *mgr + s_spec.actor_array + 4 * i).value_or(0);
        if (a == 0)
          continue;
        if (!first)
          o += ",";
        first = false;
        Object(o, guard, s_spec.afields, a);
      }
      o += "]";
    }
  }
  if (s_spec.have_players)
  {
    o += ",\"players\":";
    auto pm = Eval(guard, s_spec.players);
    if (!pm)
    {
      o += "null";
    }
    else
    {
      o += "[";
      for (u32 p = 0; p < s_spec.player_count; p++)
      {
        if (p)
          o += ",";
        const u32 a = Rd<u32>(guard, *pm + s_spec.player_array + 4 * p).value_or(0);
        if (a == 0)
          o += "null";
        else
          Object(o, guard, s_spec.pfields, a);
      }
      o += "]";
    }
  }
  if (!s_spec.watches.empty())
  {
    o += ",\"watch\":{";
    for (size_t k = 0; k < s_spec.watches.size(); k++)
    {
      const Field& f = s_spec.watches[k];
      if (k)
        o += ",";
      o += "\"" + f.name + "\":";
      if (!f.guard.empty() && !Eval(guard, f.guard))
      {
        o += "null";
        continue;
      }
      auto a = Eval(guard, f.path);
      if (!a)
        o += "null";
      else
        Value(o, guard, f.type, *a);
    }
    o += "}";
  }
  o += "}\n";
  fputs(o.c_str(), s_state);
  fflush(s_state);
}

void EmitSync(const char* kind, u32 n)
{
  if (!s_sync)
    return;
  if (strcmp(kind, "scene") == 0)
    fprintf(s_sync, "{\"sync\":\"scene\",\"n\":%u,\"mode\":%d,\"stage\":%d,\"level\":%d}\n", n,
            s_scene[0], s_scene[1], s_scene[2]);
  else
    fprintf(s_sync, "{\"sync\":\"%s\",\"n\":%u}\n", kind, n);
  fflush(s_sync);
}

// The "scene" sync point: true (and a sync line) when (mode, stage, level) changed since read n-1.
bool ScenePoint(const Core::CPUThreadGuard& guard, u32 n)
{
  s32 scene[3];
  for (int k = 0; k < 3; k++)
  {
    auto a = Eval(guard, s_spec.scene[k]);
    std::optional<s32> v = a ? Rd<s32>(guard, *a) : std::nullopt;
    scene[k] = v ? *v : (k == 0 ? -1 : 0);
  }
  const bool changed = !s_have_scene || memcmp(scene, s_scene, sizeof(scene)) != 0;
  if (changed)
  {
    memcpy(s_scene, scene, sizeof(scene));
    s_have_scene = true;
    EmitSync("scene", n);
  }
  return changed;
}

// A global's value as a number (as the state stream prints it); nullopt when it is null.
std::optional<double> GlobalValue(const Core::CPUThreadGuard& guard, const Field& f)
{
  if (!f.guard.empty() && !Eval(guard, f.guard))
    return std::nullopt;
  auto a = Eval(guard, f.path);
  if (!a)
    return std::nullopt;
  const std::string& t = f.type;
  if (t == "s8")
    return Rd<s8>(guard, *a);
  if (t == "u8")
    return Rd<u8>(guard, *a);
  if (t == "bool")
  {
    auto v = Rd<u8>(guard, *a);
    return v ? std::optional<double>(*v ? 1 : 0) : std::nullopt;
  }
  if (t == "s16")
    return Rd<s16>(guard, *a);
  if (t == "u16")
    return Rd<u16>(guard, *a);
  if (t == "s32")
    return Rd<s32>(guard, *a);
  if (t == "u32")
    return Rd<u32>(guard, *a);
  if (t == "f32")
    return Rd<float>(guard, *a);
  return std::nullopt;
}

// kSet: write a scalar global (no-op when its pointer path is null).
void SetGlobal(const Core::CPUThreadGuard& guard, const Field& f, double val)
{
  if (!f.guard.empty() && !Eval(guard, f.guard))
    return;
  auto a = Eval(guard, f.path);
  if (!a)
    return;
  const std::string& t = f.type;
  if (t == "s8" || t == "u8" || t == "bool")
    PowerPC::MMU::HostTryWrite<u8>(guard, (u8)(s32)val, *a);
  else if (t == "s16" || t == "u16")
    PowerPC::MMU::HostTryWrite<u16>(guard, (u16)(s32)val, *a);
  else if (t == "s32" || t == "u32")
    PowerPC::MMU::HostTryWrite<u32>(guard, (u32)(s64)val, *a);
  else if (t == "f32")
    PowerPC::MMU::HostTryWrite<float>(guard, (float)val, *a);
}

bool CondHolds(const Core::CPUThreadGuard& guard, const ScriptStep& st)
{
  if (!st.has_cond)
    return false;  // no condition never holds
  for (const Term& t : st.cond)
  {
    std::optional<double> v;
    if (t.key < 0)
      v = s_scene[-t.key - 1];
    else
      v = GlobalValue(guard, s_spec.globals[t.key]);
    bool any = false;
    for (double want : t.vals)
      if (std::isnan(want) ? !v : (v && *v == want))
        any = true;
    if (!any)
      return false;
  }
  return true;
}

void ScriptStop(const char* why, u32 n)
{
  s_script_done = true;
  if (!s_sync)
    return;
  if (strcmp(why, "script_timeout") == 0)
    fprintf(s_sync, "{\"sync\":\"script_timeout\",\"n\":%u,\"step\":%zu}\n", n, s_step);
  else
    fprintf(s_sync, "{\"sync\":\"%s\",\"n\":%u}\n", why, n);
  fflush(s_sync);
}

// The input of read n into pad (button, stickX, stickY). A step finished at read n ends before
// read n and the next starts at read n (zero-read steps allowed). True when a step started.
bool Script(const Core::CPUThreadGuard& guard, u32 n, u16* button, s8* sx, s8* sy)
{
  *button = 0;
  *sx = *sy = 0;
  bool started = false;
  while (!s_script_done)
  {
    if (!s_step_active)
    {
      if (s_step >= s_steps.size())
      {
        ScriptStop("script_end", n);
        break;
      }
      s_step_active = true;
      s_step_start = n;
      started = true;
      if (s_sync)
      {
        fprintf(s_sync, "{\"sync\":\"step\",\"n\":%u,\"step\":%zu}\n", n, s_step);
        fflush(s_sync);
      }
    }
    const ScriptStep& st = s_steps[s_step];
    const u32 t = n - s_step_start;
    bool finished = false;
    switch (st.kind)
    {
    case kWait:
      finished = CondHolds(guard, st);
      break;
    case kWaitReads:
    case kHold:
    case kStick:
      finished = t >= st.reads;
      break;
    case kPress:
      finished = t % st.every == 0 && CondHolds(guard, st);
      break;
    case kSet:
      for (const auto& [g, val] : st.sets)
      {
        if (g == kSetSeedOnStage)
        {
          s_seed_on_stage = (u32)(s64)val;
          s_seed_armed = true;
          continue;
        }
        SetGlobal(guard,
                  (size_t)g < s_spec.globals.size() ? s_spec.globals[g] :
                                                      s_spec.settables[g - s_spec.globals.size()],
                  val);
      }
      finished = true;
      break;
    default:
      ScriptStop("script_end", n);
      return started;
    }
    if (finished)
    {
      s_step++;
      s_step_active = false;
      continue;
    }
    if (st.timeout >= 0 && t >= (u64)st.timeout)
    {
      ScriptStop("script_timeout", n);
      break;
    }
    if (st.kind == kHold || st.kind == kStick || (st.kind == kPress && t % st.every == 0))
      *button = st.buttons;
    if (st.kind == kStick)
    {
      *sx = st.sx;
      *sy = st.sy;
    }
    break;
  }
  return started;
}

void WriteScriptPads(const Core::CPUThreadGuard& guard, u16 button, s8 sx, s8 sy)
{
  for (u32 i = 0; i < 4; i++)
  {
    u8 b[12] = {};
    if (i == 0)
    {
      b[0] = (u8)(button >> 8);
      b[1] = (u8)button;
      b[2] = (u8)sx;
      b[3] = (u8)sy;
    }
    else
    {
      b[10] = 0xFF;  // PAD_ERR_NO_CONTROLLER
    }
    for (u32 k = 0; k < 12; k++)
      PowerPC::MMU::HostTryWrite<u8>(guard, b[k], s_spec.pads + 12 * i + k);
  }
}

// PADStatus: u16 button; s8 stickX, stickY, substickX, substickY; u8 triggerL, triggerR,
// analogA, analogB; s8 err; pad. 12 bytes.
void Replay(const Core::CPUThreadGuard& guard, u32 n)
{
  for (u32 i = 0; i < 4; i++)
  {
    u8 b[12] = {};
    if (n >= s_inputs.size())
    {
      b[10] = i == 0 ? 0 : 0xFF;  // PAD_ERR_NONE / PAD_ERR_NO_CONTROLLER
    }
    else
    {
      const auto& v = s_inputs[n][i];
      if (!v[0])
      {
        b[10] = 0xFF;
      }
      else
      {
        b[0] = (u8)(v[1] >> 8);
        b[1] = (u8)v[1];
        for (int k = 0; k < 6; k++)
          b[2 + k] = (u8)v[2 + k];
      }
    }
    for (u32 k = 0; k < 12; k++)
      PowerPC::MMU::HostTryWrite<u8>(guard, b[k], s_spec.pads + 12 * i + k);
  }
  if (n >= s_inputs.size() && !s_end_reported)
  {
    s_end_reported = true;
    EmitSync("inputs_end", n);
  }
}

void Record(const Core::CPUThreadGuard& guard, u32 n)
{
  if (!s_rec)
    return;
  std::string o = "{\"n\":" + std::to_string(n) + ",\"pads\":[";
  for (u32 i = 0; i < 4; i++)
  {
    const u32 a = s_spec.pads + 12 * i;
    if (i)
      o += ",";
    if (Rd<s8>(guard, a + 10).value_or(-1) == -1)
    {
      o += "null";
      continue;
    }
    char t[96];
    snprintf(t, sizeof(t), "[%u,%d,%d,%d,%d,%u,%u]", (unsigned)Rd<u16>(guard, a).value_or(0),
             (int)Rd<s8>(guard, a + 2).value_or(0), (int)Rd<s8>(guard, a + 3).value_or(0),
             (int)Rd<s8>(guard, a + 4).value_or(0), (int)Rd<s8>(guard, a + 5).value_or(0),
             (unsigned)Rd<u8>(guard, a + 6).value_or(0), (unsigned)Rd<u8>(guard, a + 7).value_or(0));
    o += t;
  }
  o += "]}\n";
  fputs(o.c_str(), s_rec);
  fflush(s_rec);
}

void Close()
{
  for (FILE** f : {&s_sync, &s_state, &s_rec})
  {
    if (*f)
      fclose(*f);
    *f = nullptr;
  }
}
}  // namespace

u32 StageHookAddress()
{
  if (!s_spec.loaded)
    LoadSpec();
  return s_spec.on ? s_spec.stagehook : 0;
}

void OnCreateModeScreen(const Core::CPUThreadGuard& guard)
{
  if (!s_spec.on || !s_seed_armed)
    return;
  if (guard.GetSystem().GetPPCState().gpr[4] != 7)
    return;
  for (const Field& f : s_spec.globals)
  {
    if (f.name == "gGameRoot_8053AAF8->mRandom.seed")
    {
      if (auto a = Eval(guard, f.path))
      {
        PowerPC::MMU::HostTryWrite<u32>(guard, s_seed_on_stage, *a);
        fprintf(stderr, "[fsa-harness] seed %08X applied at stage build (read %u)\n", s_seed_on_stage,
                s_reads);
        s_seed_armed = false;
      }
    }
  }
}

u32 HookAddress()
{
  if (!s_spec.loaded)
    LoadSpec();
  return s_spec.on ? s_spec.hook : 0;
}

void OnPadRead(const Core::CPUThreadGuard& guard)
{
  if (!s_spec.on || s_stopped)
    return;
  const u32 n = s_reads++;
  if (s_spec.stop >= 0 && n >= (u64)s_spec.stop)
  {
    s_stopped = true;
    fprintf(stderr, "[fsa-harness] stop at read %u\n", n);
    Close();
    raise(SIGTERM);
    return;
  }
  if (s_spec.logreads)
    fprintf(stderr, "[fsa-harness] read %u\n", n);
  const bool scene = ScenePoint(guard, n);
  u16 button = 0;
  s8 sx = 0, sy = 0;
  const bool step = s_script && Script(guard, n, &button, &sx, &sy);
  bool tick;
  if (s_script)
  {
    if (scene || step)
      s_anchor = n;
    tick = n != s_anchor && (n - s_anchor) % s_spec.tick == 0;
  }
  else
  {
    tick = n % s_spec.tick == 0;
  }
  if (tick)
    EmitSync("tick", n);
  if (scene || step || tick)
    EmitState(guard, scene ? "scene" : step ? "step" : "tick", n);
  for (u32 shot : s_spec.shots)
  {
    if (shot == n)
    {
      char name[32];
      snprintf(name, sizeof(name), "n%06u", n);
      Core::SaveScreenShot(name);
    }
  }
  if (s_script)
    WriteScriptPads(guard, button, sx, sy);
  if (s_replay)
    Replay(guard, n);
  else
    Record(guard, n);
}
}  // namespace HLE_FsaHarness
