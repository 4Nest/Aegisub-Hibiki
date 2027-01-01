// Copyright (c) 2027, Aegisub-Hibiki Contributors
// SPDX-License-Identifier: BSD-3-Clause

/// @file commands.h
/// @brief Single entry point to register all hibiki/* builtin commands.

#pragma once

namespace hibiki {

void InitCommands();
void InitVideoCommands();
void InitAudioAndTimingCommands();
void InitVisualAndTrackingCommands();
void InitServiceCommands();

} // namespace hibiki
