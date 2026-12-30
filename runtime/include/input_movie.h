/* input_movie.h — record / replay the P1 controller per VBlank boundary.
 *
 * A text "movie" of exactly what reached SIO, so a run can be reproduced
 * from a savestate:
 *
 *   PSX_INPUT_RECORD=<file>   where the record hotkey (default F1) writes:
 *                             <file> minus its extension + .txt / .pst
 *                             (ending in / or \ = a folder: each recording
 *                             is a new input_<date>_<time>.txt/.pst there)
 *   PSX_INPUT_REPLAY=<file>   drive P1 from the file instead of live input
 *
 * Nothing is recorded until the hotkey is pressed. Pressing it saves the
 * machine to <base>.pst at the next safe boundary; frame 0 is the first
 * VBlank boundary after that save. Pressing it again, loading another
 * state, or quitting closes the movie. Loading <base>.pst and replaying
 * <base>.txt reproduces the run: a replay whose movie has a .pst beside it
 * loads that state itself at boot; an older movie without one starts at
 * the first savestate load (e.g. PSX_AUTOLOAD_SLOT). The replay hands P1
 * back to live input after the last recorded frame. While a movie is
 * active the mid-frame low-latency re-sample is suppressed so the pad stays
 * boundary-latched, exactly like the rollback self-check, otherwise the
 * recording would not be exact.
 *
 * Format (text, one row per CHANGE of the pad, '#' starts a comment):
 *   <frame> <buttons> <lx> <ly> <rx> <ry> <type>
 *   buttons = P1 word, active low, hex (FFFF = nothing pressed)
 *   lx..ry  = sticks, hex (80 = centred); type = SIO_PAD_* number
 *   "end <frame>" closes the recording (last recorded frame + 1).
 */
#ifndef PSXRECOMP_INPUT_MOVIE_H
#define PSXRECOMP_INPUT_MOVIE_H

#include <stdint.h>
#include "psx_netplay.h"   /* PsxNetPad */

#ifdef __cplusplus
extern "C" {
#endif

/* Reads the environment once. Cheap no-ops when neither variable is set. */
void input_movie_init(void);

/* Call at the VBlank boundary BEFORE the pad is sampled: detects a
 * completed savestate load and (re)starts the frame count. */
void input_movie_begin_frame(void);

/* Replay: 1 and *out filled when the movie owns P1 this boundary. */
int  input_movie_replay_pad(PsxNetPad *out);

/* Record: the P1 pad that was applied to SIO this boundary. */
void input_movie_note_pad(const PsxNetPad *pad);

/* Call at the VBlank boundary AFTER the pad is sampled. */
void input_movie_end_frame(void);

/* 1 while recording or replaying (after the starting load): suppress the
 * mid-frame input re-sample. */
int  input_movie_active(void);

/* PSX_INPUT_REPLAY: 0 no replay, 1 the movie drives P1 (also while its start
 * state loads), 2 the movie has ended (P1 is live again). */
int  input_movie_replay_state(void);

/* Rewind while recording. Rewind (psx_rewind.c) restores the machine
 * without a savestate load, so a recording goes on through it; what the
 * movie keeps is PSX_INPUT_REWIND_MODE:
 *   delete (default)  the movie goes back with the machine: the frame the
 *                     Rewind returned to is found by the guest cycle count
 *                     at each frame's start (the first boundary after the
 *                     restore has the count that boundary had), the rows of
 *                     that frame and later are deleted (the .txt rewritten)
 *                     and recording goes on from there. The movie replays
 *                     as if the abandoned stretch never happened.
 *   keep              the Rewind is a virtual input: the restored machine is
 *                     saved beside the movie as <base>_rwN.pst and the row
 *                     "state <frame> <base>_rwN.pst" says the machine just
 *                     before <frame> is that file; frames go on counting.
 *                     A replay loads the file when it reaches <frame> (its
 *                     frames stand still until the load is done).
 * Going back before the recording's frame 0 (delete) stops it.
 * PSX_INPUT_RECORD_AFTER_LOAD=1 (with PSX_INPUT_RECORD): the first
 * savestate load that completes starts a recording, as the record hotkey
 * pressed right then would (its start state is saved at once after it).
 * PSX_INPUT_REWIND_AT=<boundary>[:<steps>] (headless tests): at that
 * boundary since launch, open Rewind, step back <steps> snapshots and load
 * (with it set, the movie code also counts Rewind's frames, which a
 * headless run without the debug host layer does not). */
void input_movie_note_restore(void);   /* psx_frontend_on_savestate_loaded */
/* The mode at run time (a title's settings UI; any thread): 1 keep, 0
 * delete. Starts as PSX_INPUT_REWIND_MODE; takes effect at the next Rewind,
 * also within a running recording (the two kinds of rows mix). */
void input_movie_set_rewind_keep(int keep);
int  input_movie_rewind_keep(void);

/* Record hotkey: start (stages the start-state save) or stop a recording.
 * Reports on the OSD. No-op while replaying or without PSX_INPUT_RECORD. */
void input_movie_toggle_record(void);
/* 1 while a recording runs or its start save is staged. */
int  input_movie_recording(void);

/* Replay started at run time (a title's UI; emulation thread, e.g. a VBlank
 * plugin): stops a recording, loads <movie> (a .txt) and its start state
 * <movie minus extension>.pst, which a run-time replay needs, and drives P1
 * from it from that load on, as PSX_INPUT_REPLAY would (Rewind events,
 * memory inputs, the "Replay Finished" pause at its end). Another call
 * replaces the movie. When it has ended, or after _stop_replay, the run goes
 * back to what it was: recording armed again with PSX_INPUT_RECORD's path
 * (F1), else no movie. 0 = not started (the reason on the OSD). */
int  input_movie_start_replay(const char *movie);
/* Ends a run-time replay at once: P1 live again. */
void input_movie_stop_replay(void);
/* The replay (input_movie_replay_state's value, 0 none): its movie path, the
 * frame it is at and its end frame. */
int  input_movie_replay_info(char *path, int cap, uint32_t *frame, uint32_t *end);

/* Automated test harness, all optional (meant for headless A/B runs):
 *   PSX_UNTHROTTLED=1      no wall-clock pacing: run as fast as the host
 *                          can. Guest time is cycle-counted, so emulation
 *                          results are unchanged; only wall time shrinks.
 *   PSX_AUTOLOAD_SLOT=N    stage a load of savestate slot N at boot
 *   PSX_REPLAY_VIDEO=<file>  the displayed picture of every replayed frame, as
 *                          drawn (OpenGL: read back from the GPU): u32 frame, x, y,
 *                          w, h, then w * h 1555 words
 *   PSX_REPLAY_LOG=<file>  per replayed (or recorded) frame:
 *                          "frame fnv64(RAM) fnv64(VRAM)"
 *   PSX_INPUT_RECORD_AT=<start>[:<stop>]  press the record hotkey at these
 *                          boundaries since launch; with PSX_REPLAY_EXIT=1
 *                          the run exits at <stop>
 *   PSX_REPLAY_EXIT=1      exit(0) when the replay reaches its end frame
 *   PSX_REPLAY_DUMP=<frame>:<file>  write the 2 MB RAM image at that frame
 * Example: PSX_INPUT_REPLAY=lap.txt PSX_AUTOLOAD_SLOT=0 PSX_UNTHROTTLED=1
 *          PSX_REPLAY_LOG=a.log PSX_REPLAY_EXIT=1 game.exe --headless */
int  input_movie_unthrottled(void);

/* Active pause during a replay (main.cpp allows it only from the user's
 * pause): savestate.c tells the capture of the kept machine and each restore
 * of it; the replay's position (frame, row, Rewind events) is noted at the
 * capture and put back at every restore, so the pause's turns replay the kept
 * frame with the movie's pad and leaving it goes on from there. main.cpp
 * tells the pause on / off (_set); the restore after off ends the hold.
 * _held: 1 from the capture to that last restore. */
void input_movie_active_pause_set(int on);
void input_movie_active_pause_captured(void);
void input_movie_active_pause_restored(void);
int  input_movie_active_pause_held(void);

#ifdef __cplusplus
}
#endif

#endif /* PSXRECOMP_INPUT_MOVIE_H */
