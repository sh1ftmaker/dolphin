// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FSA behaviour harness (Zelda Four Swords Adventures decomp): a fixed HLE hook at the
// instruction after JUTGamePad::read's `bl PADRead`. At every hit (pad read n) it writes the
// sync and state streams, replays or records the four PADStatus, and counts n. Enabled by
// FSA_HARNESS=<spec file>; the spec is written by the decomp's tools/harness_dolphin.py and
// gives every address (see docs/HARNESS_DOLPHIN.md in the decomp).

#pragma once

#include "Common/CommonTypes.h"

namespace Core
{
class CPUThreadGuard;
class System;
}  // namespace Core

namespace HLE_FsaHarness
{
// The hook address from the spec, 0 when the harness is off.
u32 HookAddress();
void OnPadRead(const Core::CPUThreadGuard& guard);
// GameRoot_8049EF20::createModeScreen_80135020's entry, 0 when off; applies "seed_on_stage".
u32 StageHookAddress();
void OnCreateModeScreen(const Core::CPUThreadGuard& guard);
}  // namespace HLE_FsaHarness
