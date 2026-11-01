/* input_movie.h — record / replay the P1 controller per VBlank boundary.
 *
 * A text "movie" of exactly what reached SIO, so a run can be reproduced
 * from a savestate:
 *
 *   PSX_INPUT_RECORD=<file>   write the applied P1 pad every boundary
 *                             (ending in / or \ = a folder: each load starts
 *                             a new input_<date>_<time>_slotN.txt there)
 *   PSX_INPUT_REPLAY=<file>   drive P1 from the file instead of live input
 *
 * Frame 0 is the first VBlank boundary after a successful SAVESTATE LOAD.
 * Recording restarts (the file is truncated) on every load, so the file
 * always holds the run since the most recent load. Replay starts at the
 * first load after launch and hands P1 back to live input after the last
 * recorded frame. While a movie is active the mid-frame low-latency
 * re-sample is suppressed so the pad stays boundary-latched, exactly like
 * the rollback self-check, otherwise the recording would not be exact.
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

#ifdef __cplusplus
}
#endif

#endif /* PSXRECOMP_INPUT_MOVIE_H */
