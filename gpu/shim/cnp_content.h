// SPDX-License-Identifier: GPL-2.0-or-later
// Create and Play: the in-game Custom Content screen (cnp_content.cpp), drawn by the overlay
// (bbport_overlay.cpp) in place of its settings menu while it is open.
#pragma once

namespace CnpContent {

/// Present thread, with the ImGui context, while the screen is open: false when it closed itself.
bool Draw(float scale);
/// Present thread, every frame: the online room's players for the lobby cache (BB_CNP_ROSTER), every
/// 2 seconds while in_online_room() says the game is in a room.
void Tick(bool (*in_online_room)());
/// The screen became visible (refreshes the hub's list the first time and after a while). main_menu: opened by
/// the main menu's Custom Content button, so leaving it after content changed reloads the game with it.
void Shown(bool main_menu);

} // namespace CnpContent
