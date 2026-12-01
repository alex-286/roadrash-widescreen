/**
 * Holds the game while another program has the focus.
 *
 * @file background_pause.h
 * @author Alexander Schmidt
 * @copyright Copyright (C) 2026 Alexander Schmidt
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef BACKGROUND_PAUSE_H
#define BACKGROUND_PAUSE_H

#include <windows.h>

/**
 * Makes the game wait while it is in the background.
 *
 * Replaces the game's PeekMessageA and GetMessageA imports. The main window
 * must report its focus changes to BackgroundPauseActivate.
 *
 * @param [in] gameBase Module base of ROADRASH.EXE 1.0A.
 * @param [in] window The game's main window (RashRoot).
 * @return FALSE when the imports could not be replaced.
 */
BOOL BackgroundPauseInstall(DWORD gameBase, HWND window);

/**
 * Tells the pause that the game got or lost the focus.
 *
 * Called by the main window for WM_ACTIVATEAPP, after the game and
 * DirectDraw have handled it.
 *
 * @param [in] active TRUE when the game has the focus again.
 */
void BackgroundPauseActivate(BOOL active);

#endif
