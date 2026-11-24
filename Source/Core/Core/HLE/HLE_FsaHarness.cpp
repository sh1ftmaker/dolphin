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
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include <picojson.h>

#include "Core/Core.h"
#include "Core/PowerPC/MMU.h"

// Spec file (one directive per line, '#' comments; numbers in hex unless noted):
//   out DIR                 run directory: sync.jsonl, state.jsonl (and inputs.jsonl when recording)
//   inputs FILE             replay this inputs file (docs/HARNESS.md format); without it: record
//   tick N                  (decimal) tick sync points every N reads (default 60, as the port)
//   shot N                  (decimal) save a screenshot at read N (user dir ScreenShots/, as nNNNNNN)
//   stop N                  (decimal) after read N-1: close the streams and raise SIGTERM
//   hook ADDR               the instruction after `bl PADRead` in JUTGamePad::read
//   pads ADDR               JUTGamePad::mPadStatus (4 x 12-byte PADStatus)
//   scene_mode PATH | scene_stage PATH | scene_level PATH     (s32; mode is -1 when PATH is null)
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
  long long stop = -1;
  std::vector<u32> shots;
  u32 tick = 60;
  u32 hook = 0;
  u32 pads = 0;
  Path scene[3];
  std::vector<Field> globals;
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
    else if (cmd == "tick")
      s_spec.tick = std::max(1, atoi(word().c_str()));
    else if (cmd == "shot")
      s_spec.shots.push_back((u32)atoll(word().c_str()));
    else if (cmd == "stop")
      s_spec.stop = atoll(word().c_str());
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
  s_replay = !s_spec.inputs.empty();
  if (s_replay)
    LoadInputs(s_spec.inputs);
  else
    s_rec = fopen((s_spec.out + "/inputs.jsonl").c_str(), "w");
  if (s_sync)
  {
    fprintf(s_sync, "{\"sync\":\"start\",\"n\":0,\"lockstep\":true,\"record\":%s,\"replay\":%s,\"emu\":\"dolphin\"}\n",
            s_replay ? "false" : "true", s_replay ? "true" : "false");
    fflush(s_sync);
  }
  fprintf(stderr, "[fsa-harness] on: hook %08X pads %08X out %s %s (%zu reads)\n", s_spec.hook,
          s_spec.pads, s_spec.out.c_str(), s_replay ? "replay" : "record", s_inputs.size());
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

void SyncPoints(const Core::CPUThreadGuard& guard, u32 n)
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
  const bool tick = n % s_spec.tick == 0;
  if (tick)
    EmitSync("tick", n);
  if (changed || tick)
    EmitState(guard, changed ? "scene" : "tick", n);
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
  SyncPoints(guard, n);
  for (u32 shot : s_spec.shots)
  {
    if (shot == n)
    {
      char name[32];
      snprintf(name, sizeof(name), "n%06u", n);
      Core::SaveScreenShot(name);
    }
  }
  if (s_replay)
    Replay(guard, n);
  else
    Record(guard, n);
}
}  // namespace HLE_FsaHarness
