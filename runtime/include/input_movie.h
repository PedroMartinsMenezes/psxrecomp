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

/* Record hotkey: start (stages the start-state save) or stop a recording.
 * Reports on the OSD. No-op while replaying or without PSX_INPUT_RECORD. */
void input_movie_toggle_record(void);
/* 1 while a recording runs or its start save is staged. */
int  input_movie_recording(void);

/* Automated test harness, all optional (meant for headless A/B runs):
 *   PSX_UNTHROTTLED=1      no wall-clock pacing: run as fast as the host
 *                          can. Guest time is cycle-counted, so emulation
 *                          results are unchanged; only wall time shrinks.
 *   PSX_AUTOLOAD_SLOT=N    stage a load of savestate slot N at boot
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

#ifdef __cplusplus
}
#endif

#endif /* PSXRECOMP_INPUT_MOVIE_H */
