#pragma once
/* ================================================================================================
 * File: perf_run.h
 * Brief: Unattended performance run: plays the attract loop demos with the profiling cvars
 *        set, then quits, so a capture needs nobody watching it.
 *
 *        The value of a performance number is entirely in being able to compare it to the
 *        last one, and that needs the run to be identical: same demos, same order, same
 *        cvars, same start and same end. A human driving the game reproduces none of those.
 *
 * This source code is released under the GNU GPL v2 license.
 * ================================================================================================ */

namespace ps2::test {

// Registers the "ps2_perftest" cvar. Call once from PS2_RefInit, in every build.
// Builds without the profiler can't run the test, but they register the cvar
// anyway. It is archived, and an archived cvar a build never registers is
// dropped from config.cfg on quit, so switching between debug and release
// builds would otherwise add and remove its line each time.
void RegisterPerfTestCvar();

#if PS2_QUAKE_PROFILE
// Advances the performance run by one frame. Call every frame from PS2_EndFrame.
// Gated by the "ps2_perftest" cvar; a no-op when it is 0 and once the run is over.
//
// To arm a run, add this to baseq2/config.cfg with the game closed:
//
//     set ps2_perftest "1"
//
// From there it takes itself: forces "developer 0" and "ps2_frame_log 1", turns
// off the on-screen debug panels (1.80ms a frame, and the frame log records
// everything they show), drops whatever the startup left running, plays each
// attract loop demo once, ends the frame log cleanly, puts developer and the
// panels back as they were (the frame log goes off), and quits. <gamedir>/frame_log.qflg
// then holds one complete capture, terminated by an End record ("FLOG#end" once
// decoded) so a truncated one is recognisable. With "ps2_test_quit 0" it stays up
// instead, and can be armed again (test_quit.h); a second run appends to the same
// frame log.
//
// "2" is the GPU sampler's run (GPU sampler builds only, cmd_buffer.h): the two demos three times
// in one boot, pipelined, then with ps2_gs_serial 1, then serial with ps2_gs_nofill 1, each pass
// opened by an FLOG#seg row naming it. The serial passes give every chain's whole cost split by
// state, and the difference between the last two the GS's pixel work. The cinematics stay out:
// they draw one textured quad. A build without the sampler runs "2" as "1".
//
// One shot: the cvar is archived and set back to 0 before quitting, so the config
// written on the way out disarms the next launch. A run that does not finish
// stays armed, which is what you want when the emulator was closed mid-capture.
//
// Do not enable alongside "ps2_testmaps" - both drive the server through the
// command buffer and would fight over it.
void RunPerfTest();
#endif // PS2_QUAKE_PROFILE

} // namespace ps2::test
