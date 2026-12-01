/**
 * Holds the game while another program has the focus.
 *
 * ROADRASH.EXE 1.0A does not react to losing the focus: its main window
 * (RashRoot, 0x4232A0) leaves WM_ACTIVATEAPP to DefWindowProc. In the
 * background, a race goes on with its sound, the menu music keeps playing,
 * and after a minute in the menus the attract mode (timer 9 of RashRoot)
 * opens a video in a topmost window over the other programs.
 *
 * The game's main thread reads its messages with PeekMessageA (races,
 * FUN_00442E10) and GetMessageA (menus, videos). Both import slots lead
 * here. When the game has lost the focus, the next of these calls waits
 * until it has the focus again. Meanwhile only the messages that Windows
 * sends are handled (among them WM_ACTIVATEAPP); posted messages stay in
 * the queue, so no timer fires and no game code runs. The joystick messages
 * the game asked for with joySetCapture are dropped while waiting. The wait
 * ends with WM_ACTIVATEAPP or when a window of the game is the foreground
 * window again.
 *
 * Around the wait, the game's sound is held as its own pause (VK_PAUSE,
 * FUN_004431D0) holds it: the race sounds (FUN_00436260 / FUN_004362A0)
 * and the race music (FUN_00433D70 / FUN_00433DA0). The menu music thread
 * gets its own Stop and Play messages, and a video is paused through MCI
 * and its window hidden. A due attract timer starts its minute again.
 *
 * The race counts its ticks from the start of its clock (0x482B60) and,
 * when it falls behind, runs up to 20 ticks per frame to catch up, which
 * makes everything in view fly by. The wait is taken off that clock, and so
 * are the stalls of more than a quarter of a second around it: DirectDraw
 * sets the display mode when the game loses the focus and again when it is
 * back, which can take seconds.
 *
 * Games over a network or modem are not held, because the other player's
 * game would go on.
 *
 * @file background_pause.cpp
 * @author Alexander Schmidt
 * @copyright Copyright (C) 2026 Alexander Schmidt
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "background_pause.h"
#include "road_rash_patch.h"

#include <intrin.h>

#pragma intrinsic(_ReturnAddress)

/**
 * The preferred load address of ROADRASH.EXE, which its absolute addresses
 * assume.
 */
static const DWORD kImageBase = 0x00400000;
/** The game's import slot of PeekMessageA. */
static const DWORD kPeekMessageIatVa = 0x004CA874;
/** The game's import slot of GetMessageA. */
static const DWORD kGetMessageIatVa = 0x004CA89C;
/** Nonzero (DWORD) while FUN_004163D0 runs a race. */
static const DWORD kRaceRunningVa = 0x00466680;
/**
 * The QueryPerformanceCounter value the race counts its ticks from
 * (LARGE_INTEGER, set by FUN_004163B0).
 */
static const DWORD kRaceClockStartVa = 0x00482B60;
/** Nonzero (BYTE) while the game's own pause message shows (FUN_004431D0). */
static const DWORD kGamePausedVa = 0x004753B8;
/** Nonzero (BYTE) while the race music plays. */
static const DWORD kRaceMusicVa = 0x004C4174;
/** Two flags (BYTE): either is set in a game over a network or modem. */
static const DWORD kLinkedGameVa[] = { 0x004C5AF9, 0x004C5B00 };
/**
 * FUN_00442E10, one frame of the race loop: its PeekMessageA calls return
 * into [kRaceFrameVa, kRaceFrameEndVa). Only there are the race sounds set
 * up for certain.
 */
static const DWORD kRaceFrameVa = 0x00442E10;
/** The end of FUN_00442E10 (FUN_00442F60 follows). */
static const DWORD kRaceFrameEndVa = 0x00442F60;
/** FUN_00436260: stops the race sounds that play. */
static const DWORD kStopSoundsVa = 0x00436260;
/** FUN_004362A0: plays the sounds FUN_00436260 stopped. */
static const DWORD kResumeSoundsVa = 0x004362A0;
/** FUN_00433D70: pauses the race music (midiStreamPause). */
static const DWORD kPauseRaceMusicVa = 0x00433D70;
/** FUN_00433DA0: plays the race music on (midiStreamRestart). */
static const DWORD kResumeRaceMusicVa = 0x00433DA0;
/** The handle of the menu music thread (MusicThread, 0x403040). */
static const DWORD kMusicThreadVa = 0x004C807C;
/** The id of the menu music thread. */
static const DWORD kMusicThreadIdVa = 0x004753F4;
/** Nonzero (DWORD) while the menu music's sound buffer plays. */
static const DWORD kMusicPlayingVa = 0x004638F0;
/** The music thread's registered message "Stop playing the song". */
static const DWORD kMusicStopMessageVa = 0x004C8000;
/** The music thread's registered message "Play the song". */
static const DWORD kMusicPlayMessageVa = 0x004C8004;
/** The handle of the video window. */
static const DWORD kVideoWindowVa = 0x0047E9B8;
/** The MCI device of the video. */
static const DWORD kVideoDeviceVa = 0x0047E9AC;
/**
 * Set (BYTE) to make the video loop (FUN_00402B30) ignore the next
 * MM_MCINOTIFY, which would end the video.
 */
static const DWORD kVideoSkipNotifyVa = 0x0047E9B0;

/** The id of the attract mode timer of RashRoot. */
static const UINT_PTR kAttractTimerId = 9;
/** The delay of the attract mode timer in milliseconds. */
static const UINT kAttractTimerDelay = 60000;
/** The first joystick message joySetCapture posts (MM_JOY1MOVE). */
static const UINT kFirstJoystickMessage = 0x03A0;
/** The last joystick message joySetCapture posts (MM_JOY2BUTTONUP). */
static const UINT kLastJoystickMessage = 0x03B8;
/**
 * How often the foreground window is checked while waiting, in
 * milliseconds. On Windows 11 the game gets no WM_ACTIVATEAPP when it has
 * the focus again; this check ends the wait then.
 */
static const DWORD kForegroundPollDelay = 50;
/**
 * How often the game's message calls check the foreground window, in
 * milliseconds (see CheckForeground).
 */
static const DWORD kBackgroundCheckDelay = 250;
/** The largest number of pauses written to the log. */
static const DWORD kMaxPauseLogs = 8;
/**
 * How long after a wait the race clock still skips stalls, in milliseconds:
 * DirectDraw sets the display mode again when the game is back, which can
 * take a few seconds.
 */
static const DWORD kSettleTime = 5000;

/** PeekMessageA. */
typedef BOOL (WINAPI *PeekMessageFn)(LPMSG, HWND, UINT, UINT, UINT);
/** GetMessageA. */
typedef BOOL (WINAPI *GetMessageFn)(LPMSG, HWND, UINT, UINT);
/** mciSendCommandA, looked up at run time. */
typedef MCIERROR (WINAPI *MciSendCommandFn)(
    MCIDEVICEID, UINT, DWORD_PTR, DWORD_PTR);
/** A game function without parameters. */
typedef void (__cdecl *GameFunctionFn)();

/** Module base of ROADRASH.EXE; 0 before BackgroundPauseInstall. */
static DWORD g_pauseBase = 0;
/** The game's main window. */
static HWND g_rootWindow = NULL;
/** The game's main thread, which owns g_rootWindow. */
static DWORD g_gameThreadId = 0;
/** The function the PeekMessageA import slot held. */
static PeekMessageFn g_originalPeekMessage = NULL;
/** The function the GetMessageA import slot held. */
static GetMessageFn g_originalGetMessage = NULL;
/** TRUE while another program has the focus. */
static volatile BOOL g_inBackground = FALSE;
/** TRUE while WaitInBackground runs. */
static BOOL g_waiting = FALSE;
/** The number of pauses written to the log. */
static DWORD g_pauseLogCount = 0;
/** The last video window OwnVideoWindow gave to RashRoot. */
static HWND g_ownedVideo = NULL;
/** GetTickCount at the last check of CheckForeground. */
static DWORD g_lastForegroundCheck = 0;
/** The checks in a row that found another program in front. */
static DWORD g_backgroundChecks = 0;
/** TRUE when CheckForeground, not WM_ACTIVATEAPP, started the wait. */
static BOOL g_noticedByCheck = FALSE;
/** TRUE during a PeekMessageA of the race loop's frame (FUN_00442E10). */
static BOOL g_inRaceFrame = FALSE;
/** Set by WaitInBackground; tells PausingPeekMessage that its call waited. */
static BOOL g_pausedInCall = FALSE;
/** TRUE once the game has waited; g_resumedTick is then valid. */
static BOOL g_hasResumed = FALSE;
/** GetTickCount when the last wait ended. */
static DWORD g_resumedTick = 0;
/**
 * The shortest stall taken off the race clock, in performance counter
 * units (a quarter of a second; a frame takes far less).
 */
static LONGLONG g_stallLimit = 0;
/** The performance counter when the last PeekMessageA of a race returned. */
static LONGLONG g_lastPeekExit = 0;
/** The race clock's start at that time, to notice that the game reset it. */
static LONGLONG g_lastClockStart = 0;

/**
 * Writes a line to the log.
 *
 * @param [in] text The line, without line break.
 */
static void LogPause(const CHAR* text)
{
    LogProxyMessage(text, NULL, 0);
}

/**
 * Converts an address of the game's image to the loaded module.
 *
 * @param [in] va The address for the preferred image base.
 * @return The address in the loaded module.
 */
static DWORD GameVa(DWORD va)
{
    return g_pauseBase - kImageBase + va;
}

/**
 * Reads a byte of the game.
 *
 * @param [in] va The address for the preferred image base.
 * @return The byte.
 */
static BYTE GameByte(DWORD va)
{
    return *reinterpret_cast<BYTE*>(GameVa(va));
}

/**
 * Reads a DWORD of the game.
 *
 * @param [in] va The address for the preferred image base.
 * @return The DWORD.
 */
static DWORD GameDword(DWORD va)
{
    return *reinterpret_cast<DWORD*>(GameVa(va));
}

/**
 * Calls a game function without parameters.
 *
 * @param [in] va The address of the function for the preferred image base.
 */
static void CallGame(DWORD va)
{
    reinterpret_cast<GameFunctionFn>(GameVa(va))();
}

/**
 * Overwrites a pointer in the import table.
 *
 * @param [in,out] slot The pointer.
 * @param [in] value The new value.
 * @param [out] original Receives the old value.
 * @return FALSE when the memory could not be made writable.
 */
static BOOL PatchSlot(LPVOID* slot, LPVOID value, LPVOID* original)
{
    DWORD oldProtection;
    DWORD ignoredProtection;

    if (!VirtualProtect(slot, sizeof(LPVOID), PAGE_READWRITE, &oldProtection))
    {
        return FALSE;
    }

    *original = *slot;
    *slot = value;
    VirtualProtect(slot, sizeof(LPVOID), oldProtection, &ignoredProtection);
    return TRUE;
}

static BOOL WINAPI PausingPeekMessage(
    LPMSG message, HWND window, UINT first, UINT last, UINT removal);
static BOOL WINAPI PausingGetMessage(
    LPMSG message, HWND window, UINT first, UINT last);

/**
 * Puts the import hooks back in front of a DLL that replaced them.
 *
 * A DirectDraw wrapper behind ChainDll may write its own functions into
 * the game's import slots later; the hook then calls that function.
 */
static void ReassertHooks()
{
    LPVOID* peekSlot = reinterpret_cast<LPVOID*>(GameVa(kPeekMessageIatVa));
    LPVOID* getSlot = reinterpret_cast<LPVOID*>(GameVa(kGetMessageIatVa));
    LPVOID peekHook = reinterpret_cast<LPVOID>(PausingPeekMessage);
    LPVOID getHook = reinterpret_cast<LPVOID>(PausingGetMessage);

    if (*peekSlot != peekHook && *peekSlot != NULL)
    {
        PatchSlot(
            peekSlot, peekHook,
            reinterpret_cast<LPVOID*>(&g_originalPeekMessage));
    }

    if (*getSlot != getHook && *getSlot != NULL)
    {
        PatchSlot(
            getSlot, getHook,
            reinterpret_cast<LPVOID*>(&g_originalGetMessage));
    }
}

/**
 * Tells whether the game is played over a network or modem.
 *
 * @return TRUE for a linked game.
 */
static BOOL IsLinkedGame()
{
    DWORD index;

    for (index = 0; index < sizeof(kLinkedGameVa) / sizeof(kLinkedGameVa[0]);
        ++index)
    {
        if (GameByte(kLinkedGameVa[index]) != 0)
        {
            return TRUE;
        }
    }

    return FALSE;
}

/**
 * Tells whether a window of this process is the foreground window.
 *
 * @return TRUE when the game has the focus.
 */
static BOOL GameIsForeground()
{
    HWND foreground = GetForegroundWindow();
    DWORD processId = 0;

    if (foreground == NULL)
    {
        return FALSE;
    }

    GetWindowThreadProcessId(foreground, &processId);
    return processId == GetCurrentProcessId();
}

/**
 * Tells whether a window of another program is the foreground window.
 *
 * No foreground window at all (for a moment while the display mode or the
 * focus changes) does not count.
 *
 * @return TRUE when another program has the focus.
 */
static BOOL OtherProgramIsForeground()
{
    HWND foreground = GetForegroundWindow();
    DWORD processId = 0;

    if (foreground == NULL)
    {
        return FALSE;
    }

    GetWindowThreadProcessId(foreground, &processId);
    return processId != 0 && processId != GetCurrentProcessId();
}

/**
 * Gives mciSendCommandA of winmm.dll, which the game has loaded.
 *
 * @return The function, or NULL.
 */
static MciSendCommandFn MciSendCommand()
{
    HMODULE winmm = GetModuleHandleA("winmm.dll");

    return winmm != NULL ?
        reinterpret_cast<MciSendCommandFn>(
            GetProcAddress(winmm, "mciSendCommandA")) :
        NULL;
}

/** What PauseGame held, for ResumeGame. */
struct HeldGame
{
    /** TRUE when the race sounds and race music were held. */
    BOOL raceSound;
    /** TRUE when the menu music was stopped. */
    BOOL menuMusic;
    /** The video window that was hidden, or NULL. */
    HWND videoWindow;
    /** TRUE when the video was paused through MCI. */
    BOOL videoPaused;
};

/**
 * Holds the game's sound, music and video.
 *
 * @param [out] held Receives what was held.
 */
static void PauseGame(HeldGame* held)
{
    HWND video = *reinterpret_cast<HWND*>(GameVa(kVideoWindowVa));

    held->raceSound = FALSE;
    held->menuMusic = FALSE;
    held->videoWindow = NULL;
    held->videoPaused = FALSE;

    // Only from a frame of the race loop: while a race is being set up, the
    // sound buffers the game's functions go through may not exist yet. While
    // the game's own pause message shows, it holds the sound itself and
    // plays it on when the player presses a key.
    if (g_inRaceFrame && GameDword(kRaceRunningVa) != 0 &&
        GameByte(kGamePausedVa) == 0)
    {
        held->raceSound = TRUE;
        if (GameByte(kRaceMusicVa) != 0)
        {
            CallGame(kPauseRaceMusicVa);
        }

        CallGame(kStopSoundsVa);
    }

    if (GameDword(kMusicThreadVa) != 0 && GameDword(kMusicPlayingVa) != 0 &&
        PostThreadMessageA(
            GameDword(kMusicThreadIdVa), GameDword(kMusicStopMessageVa), 0, 0))
    {
        held->menuMusic = TRUE;
    }

    // (Not only while it is visible: when DirectDraw minimizes RashRoot,
    // Windows hides the video window with it, before this runs.)
    if (video != NULL && IsWindow(video))
    {
        MciSendCommandFn mciSendCommand = MciSendCommand();
        MCIDEVICEID device =
            static_cast<MCIDEVICEID>(GameDword(kVideoDeviceVa));

        if (mciSendCommand != NULL && device != 0)
        {
            MCI_STATUS_PARMS status;
            MCI_GENERIC_PARMS pause;

            ZeroMemory(&status, sizeof(status));
            ZeroMemory(&pause, sizeof(pause));
            status.dwItem = MCI_STATUS_MODE;
            if (mciSendCommand(
                    device, MCI_STATUS, MCI_STATUS_ITEM | MCI_WAIT,
                    reinterpret_cast<DWORD_PTR>(&status)) == 0 &&
                status.dwReturn == MCI_MODE_PLAY &&
                mciSendCommand(
                    device, MCI_PAUSE, MCI_WAIT,
                    reinterpret_cast<DWORD_PTR>(&pause)) == 0)
            {
                held->videoPaused = TRUE;
            }
        }

        // The video window is topmost and would stay over other programs.
        if (IsWindowVisible(video))
        {
            ShowWindow(video, SW_HIDE);
            held->videoWindow = video;
        }
        else if (held->videoPaused)
        {
            held->videoWindow = video;
        }
    }
}

/**
 * Plays on what PauseGame held.
 *
 * @param [in] held What was held.
 */
static void ResumeGame(const HeldGame* held)
{
    if (held->videoWindow != NULL && IsWindow(held->videoWindow))
    {
        // Without taking the focus, which Alt+Tab may be moving on again.
        // (RashRoot may stay minimized on Windows 11 although the game is
        // back, so Windows would not show the window again by itself.)
        if (!IsWindowVisible(held->videoWindow))
        {
            ShowWindow(held->videoWindow, SW_SHOWNA);
        }

        if (held->videoPaused)
        {
            MciSendCommandFn mciSendCommand = MciSendCommand();
            MCIDEVICEID device =
                static_cast<MCIDEVICEID>(GameDword(kVideoDeviceVa));
            MCI_GENERIC_PARMS resume;

            ZeroMemory(&resume, sizeof(resume));
            resume.dwCallback = reinterpret_cast<DWORD_PTR>(held->videoWindow);

            // As the game does after a screenshot during a video (FUN_00402B30):
            // the new notification replaces the one of MCI_PLAY, which then
            // arrives early and must not end the video.
            if (mciSendCommand != NULL && device != 0 &&
                mciSendCommand(
                    device, MCI_RESUME, MCI_NOTIFY,
                    reinterpret_cast<DWORD_PTR>(&resume)) == 0)
            {
                *reinterpret_cast<BYTE*>(GameVa(kVideoSkipNotifyVa)) = 1;
            }
        }
    }

    if (held->menuMusic)
    {
        PostThreadMessageA(
            GameDword(kMusicThreadIdVa), GameDword(kMusicPlayMessageVa), 0, 0);
    }

    if (held->raceSound)
    {
        CallGame(kResumeSoundsVa);
        if (GameByte(kRaceMusicVa) != 0)
        {
            CallGame(kResumeRaceMusicVa);
        }
    }
}

/**
 * Tells whether a message is the attract mode timer of RashRoot.
 *
 * @param [in] message The message.
 * @return TRUE for that timer.
 */
static BOOL IsAttractTimer(const MSG* message)
{
    return message->message == WM_TIMER && message->hwnd == g_rootWindow &&
        message->wParam == kAttractTimerId && message->lParam == 0;
}

/**
 * Starts the minute of the attract mode again when its timer came due in
 * the background, so no video starts as soon as the game is back.
 *
 * Timer messages of RashRoot that are due are dropped; the other timers
 * repeat by themselves.
 *
 * @param [in,out] taken The message the game's call took before it waited,
 * or NULL; the attract timer becomes WM_NULL.
 */
static void RestartAttractTimer(MSG* taken)
{
    MSG message;
    BOOL due = FALSE;

    if (taken != NULL && IsAttractTimer(taken))
    {
        taken->message = WM_NULL;
        due = TRUE;
    }

    while (g_originalPeekMessage(
        &message, g_rootWindow, WM_TIMER, WM_TIMER, PM_REMOVE))
    {
        if (IsAttractTimer(&message))
        {
            due = TRUE;
        }
    }

    if (due)
    {
        SetTimer(g_rootWindow, kAttractTimerId, kAttractTimerDelay, NULL);
    }
}

/**
 * Waits while the game is in the background.
 *
 * Called on the game's main thread before and after it reads a message.
 *
 * @param [in,out] taken The message the call has taken, or NULL.
 */
static void WaitInBackground(MSG* taken)
{
    static BOOL linkedLogged = FALSE;
    HeldGame held;
    DWORD lastPoll;
    BOOL logged;

    if (!g_inBackground || g_waiting)
    {
        return;
    }

    if (IsLinkedGame())
    {
        if (!linkedLogged)
        {
            linkedLogged = TRUE;
            LogPause("AllowAltTab: a game over a network or modem does not wait in the background.");
        }

        return;
    }

    g_waiting = TRUE;

    // Written before anything is held, so a crash while holding still
    // shows that the game was about to wait.
    logged = g_pauseLogCount < kMaxPauseLogs;
    if (logged)
    {
        ++g_pauseLogCount;
        LogPause(g_noticedByCheck ?
            "AllowAltTab: another program is in front (seen without WM_ACTIVATEAPP); the game waits." :
            "AllowAltTab: another program has the focus; the game waits.");
    }

    PauseGame(&held);

    if (logged)
    {
        CHAR line[160];

        wsprintfA(
            line,
            "AllowAltTab: held:%s%s%s%s.",
            held.raceSound ? " race sound" : "",
            held.menuMusic ? " menu music" : "",
            held.videoWindow == NULL ? "" :
                held.videoPaused ? " video" : " video window (not playing)",
            held.raceSound || held.menuMusic || held.videoWindow != NULL ?
                "" : " nothing");
        LogPause(line);
    }
    lastPoll = GetTickCount();

    while (g_inBackground)
    {
        MSG message;

        while (g_originalPeekMessage(
            &message, NULL, kFirstJoystickMessage, kLastJoystickMessage,
            PM_REMOVE))
        {
        }

        // (No QS_INPUT: with QS_RAWINPUT in it, Windows 9x refuses the call.)
        if (MsgWaitForMultipleObjects(
                0, NULL, FALSE, kForegroundPollDelay,
                QS_SENDMESSAGE | QS_POSTMESSAGE) == WAIT_FAILED)
        {
            Sleep(kForegroundPollDelay);
        }

        // Handles the sent messages and the focus changes Windows queues for
        // the game (a PeekMessage for no message at all skips the latter,
        // and the game could not be brought back); takes no message.
        g_originalPeekMessage(&message, NULL, 0, 0, PM_NOREMOVE);

        if (g_inBackground && GetTickCount() - lastPoll >= kForegroundPollDelay)
        {
            lastPoll = GetTickCount();
            if (GameIsForeground())
            {
                g_inBackground = FALSE;
            }
        }
    }

    g_pausedInCall = TRUE;
    g_hasResumed = TRUE;
    g_resumedTick = GetTickCount();
    RestartAttractTimer(taken);
    ResumeGame(&held);

    if (logged)
    {
        LogPause("AllowAltTab: the game has the focus again and goes on.");
    }

    g_waiting = FALSE;
}

/**
 * Makes the video window a window of RashRoot.
 *
 * The game creates the video window without an owner, so Alt+Tab lists it
 * as a program of its own: Alt+Tab during a video switches to RashRoot,
 * not away from the game. Owned by RashRoot, it is part of the game's
 * entry.
 */
static void OwnVideoWindow()
{
    HWND video = *reinterpret_cast<HWND*>(GameVa(kVideoWindowVa));

    if (video != NULL && video != g_ownedVideo && IsWindow(video) &&
        GetWindow(video, GW_OWNER) == NULL)
    {
        SetWindowLongA(
            video, GWL_HWNDPARENT, reinterpret_cast<LONG>(g_rootWindow));
        g_ownedVideo = video;
    }
}

/**
 * Gives RashRoot the focus messages the video loop would drop.
 *
 * The video loop (FUN_004023E0) dispatches only the messages of the video
 * window. When the game comes back during a video, Windows queues
 * WM_SYSCOMMAND SC_RESTORE and WM_ACTIVATEAPP for RashRoot; without them,
 * RashRoot stays minimized, DirectDraw does not take the screen back, and
 * the video plays over the desktop and the menus stay black after it.
 *
 * @param [in,out] message The message the video loop took; becomes WM_NULL
 * when it was dispatched here.
 */
static void PassFocusMessage(MSG* message)
{
    HWND video;

    if (message->hwnd != g_rootWindow ||
        !(message->message == WM_ACTIVATEAPP ||
          (message->message == WM_SYSCOMMAND &&
           (message->wParam & 0xFFF0) == SC_RESTORE)))
    {
        return;
    }

    video = *reinterpret_cast<HWND*>(GameVa(kVideoWindowVa));
    if (video == NULL || !IsWindow(video))
    {
        return;
    }

    DispatchMessageA(message);
    message->message = WM_NULL;

    // Nothing draws the screen around the video until it ends, and RashRoot
    // does not paint itself: without this, the desktop would show around
    // the video. The game draws the menus over it later.
    {
        HDC dc = GetDC(g_rootWindow);

        if (dc != NULL)
        {
            RECT area;

            GetClientRect(g_rootWindow, &area);
            FillRect(dc, &area, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            ReleaseDC(g_rootWindow, dc);
        }
    }
}

/**
 * Notices that the game is in the background without its WM_ACTIVATEAPP.
 *
 * DirectDraw can keep WM_ACTIVATEAPP from the game, for example when the
 * player switches back while it still sets the display mode for the
 * switch away; the game would then go on in the background. Every
 * kBackgroundCheckDelay milliseconds the foreground window is checked;
 * after two checks in a row with a window of another program in front, the
 * game counts as in the background.
 */
static void CheckForeground()
{
    DWORD now = GetTickCount();

    if (g_inBackground || now - g_lastForegroundCheck < kBackgroundCheckDelay)
    {
        return;
    }

    g_lastForegroundCheck = now;
    if (!OtherProgramIsForeground())
    {
        g_backgroundChecks = 0;
        return;
    }

    ++g_backgroundChecks;
    if (g_backgroundChecks >= 2)
    {
        g_backgroundChecks = 0;
        ReassertHooks();
        g_noticedByCheck = TRUE;
        g_inBackground = TRUE;
    }
}

/**
 * Tells whether the caller is the game's main thread.
 *
 * @return TRUE on the thread of RashRoot.
 */
static BOOL OnGameThread()
{
    return GetCurrentThreadId() == g_gameThreadId;
}

/**
 * Replaces the game's PeekMessageA: waits while the game is in the
 * background.
 *
 * @param [out] message Receives the message.
 * @param [in] window Passed on.
 * @param [in] first Passed on.
 * @param [in] last Passed on.
 * @param [in] removal Passed on.
 * @return The result of PeekMessageA.
 */
static BOOL WINAPI PausingPeekMessage(
    LPMSG message, HWND window, UINT first, UINT last, UINT removal)
{
    LARGE_INTEGER* clockStart;
    LARGE_INTEGER entry;
    LARGE_INTEGER exit;
    LONGLONG startAtEntry;
    LONGLONG stallBefore;
    BOOL settling;
    BOOL result;

    if (!OnGameThread() || g_pauseBase == 0 || g_waiting)
    {
        return g_originalPeekMessage(message, window, first, last, removal);
    }

    {
        DWORD caller = reinterpret_cast<DWORD>(_ReturnAddress());

        g_inRaceFrame =
            caller >= GameVa(kRaceFrameVa) && caller < GameVa(kRaceFrameEndVa);
    }

    clockStart = reinterpret_cast<LARGE_INTEGER*>(GameVa(kRaceClockStartVa));
    QueryPerformanceCounter(&entry);
    settling = g_hasResumed && GetTickCount() - g_resumedTick < kSettleTime;

    // A stall since the last call of the same race (DirectDraw setting the
    // display mode in a Flip), taken off now shortly after a wait, or below
    // when this call waits.
    stallBefore = 0;
    if (g_lastPeekExit != 0 && GameDword(kRaceRunningVa) != 0 &&
        clockStart->QuadPart == g_lastClockStart &&
        entry.QuadPart - g_lastPeekExit > g_stallLimit)
    {
        stallBefore = entry.QuadPart - g_lastPeekExit;
        if (settling)
        {
            clockStart->QuadPart += stallBefore;
            stallBefore = 0;
        }
    }

    g_pausedInCall = FALSE;
    startAtEntry = clockStart->QuadPart;

    CheckForeground();
    WaitInBackground(NULL);
    result = g_originalPeekMessage(message, window, first, last, removal);

    // The call may have handled the WM_ACTIVATEAPP of losing the focus.
    WaitInBackground(
        result && (removal & PM_REMOVE) != 0 ? message : NULL);

    // The race counts its ticks from the start of its clock and runs up to
    // 20 per frame to catch up. The wait, and DirectDraw setting the display
    // mode while handling the focus change in this call, are taken off the
    // clock, so the race neither jumps ahead nor runs fast afterwards.
    QueryPerformanceCounter(&exit);
    if (GameDword(kRaceRunningVa) != 0)
    {
        // (Unless the game started the clock anew during the call.)
        if (clockStart->QuadPart == startAtEntry)
        {
            LONGLONG lost = 0;

            if ((g_pausedInCall || settling) &&
                exit.QuadPart - entry.QuadPart > g_stallLimit)
            {
                lost += exit.QuadPart - entry.QuadPart;
            }

            if (g_pausedInCall)
            {
                lost += stallBefore;
            }

            clockStart->QuadPart += lost;
        }

        g_lastPeekExit = exit.QuadPart;
        g_lastClockStart = clockStart->QuadPart;
    }
    else
    {
        g_lastPeekExit = 0;
    }

    g_inRaceFrame = FALSE;
    return result;
}

/**
 * Replaces the game's GetMessageA: waits while the game is in the
 * background.
 *
 * @param [out] message Receives the message.
 * @param [in] window Passed on.
 * @param [in] first Passed on.
 * @param [in] last Passed on.
 * @return The result of GetMessageA.
 */
static BOOL WINAPI PausingGetMessage(
    LPMSG message, HWND window, UINT first, UINT last)
{
    BOOL result;

    if (!OnGameThread() || g_pauseBase == 0)
    {
        return g_originalGetMessage(message, window, first, last);
    }

    // The video loop (FUN_004023E0) reads its messages here.
    OwnVideoWindow();
    CheckForeground();
    WaitInBackground(NULL);
    result = g_originalGetMessage(message, window, first, last);

    // GetMessageA returns once BackgroundPauseActivate posted its WM_NULL.
    WaitInBackground(result != 0 && result != -1 ? message : NULL);

    if (result != 0 && result != -1)
    {
        PassFocusMessage(message);
    }
    return result;
}

BOOL BackgroundPauseInstall(DWORD gameBase, HWND window)
{
    LPVOID* peekSlot;
    LPVOID* getSlot;

    if (g_pauseBase != 0)
    {
        return TRUE;
    }

    g_pauseBase = gameBase;
    peekSlot = reinterpret_cast<LPVOID*>(GameVa(kPeekMessageIatVa));
    getSlot = reinterpret_cast<LPVOID*>(GameVa(kGetMessageIatVa));
    if (*peekSlot == NULL || *getSlot == NULL)
    {
        g_pauseBase = 0;
        LogPause("AllowAltTab: the game goes on in the background: its message imports are missing.");
        return FALSE;
    }

    g_rootWindow = window;
    g_gameThreadId = GetWindowThreadProcessId(window, NULL);
    {
        LARGE_INTEGER frequency;

        if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart == 0)
        {
            g_pauseBase = 0;
            LogPause("AllowAltTab: the game goes on in the background: there is no performance counter.");
            return FALSE;
        }

        // A quarter, shifted in halves (no CRT for a 64-bit shift).
        {
            LARGE_INTEGER limit;

            limit.LowPart = (frequency.LowPart >> 2) |
                (static_cast<DWORD>(frequency.HighPart) << 30);
            limit.HighPart = frequency.HighPart >> 2;
            g_stallLimit = limit.QuadPart;
        }
    }

    ReassertHooks();
    if (g_originalPeekMessage == NULL || g_originalGetMessage == NULL)
    {
        // A hook that is in only passes its calls on: g_inBackground stays
        // FALSE without g_pauseBase.
        g_pauseBase = 0;
        LogPause("AllowAltTab: the game goes on in the background: its message imports cannot be replaced.");
        return FALSE;
    }

    LogPause("AllowAltTab: the game will wait while another program has the focus.");
    return TRUE;
}

void BackgroundPauseActivate(BOOL active)
{
    if (g_pauseBase == 0)
    {
        return;
    }

    if (active)
    {
        g_inBackground = FALSE;
        return;
    }

    ReassertHooks();
    g_noticedByCheck = FALSE;
    g_inBackground = TRUE;

    // Wakes a GetMessageA that waits in the menus, so the game is held at
    // once and not only with the next timer.
    PostThreadMessageA(g_gameThreadId, WM_NULL, 0, 0);
}
