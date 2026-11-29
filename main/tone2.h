/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * The Khadas Tone2's own volume, over its 40-pin header's serial port (step 52).
 *
 * Protocol from Khadas (12 Nov 2026): 115200 8N1, 3.3 V. Four raw bytes each way: 4B 31 XX 73.
 *   XX = 00: ask for the volume; the Tone2 answers 4B 31 <step> 73.
 *   XX = 01 .. 21 (1 .. 33): set that step. 01 is silent (their "mute"), 21 the loudest.
 * Mute is done the way Khadas suggest: remember the step, set 01, and set the step again to unmute.
 * The Tone2's input must be "GPIO I2S" (double-press its knob, turn to GPIO I2S).
 *
 * Wiring (P4 GPIO -> P4 header pin -> Tone2 header pin):
 *   P4 sends:    GPIO4 -> 17 -> 16 (Tone2 receives)
 *   P4 receives: GPIO5 -> 15 -> 15 (Tone2 sends)
 *   GND is already shared (Tone2 pin 34).
 *
 * Its DAC chip's digital filter, from Khadas (17 Nov 2026), also four bytes: 4B 35 XX 73.
 *   XX = 00: ask which filter; the Tone2 answers 4B 35 <filter> 73.
 *   XX = 01 linear-phase fast, 02 linear-phase slow, 03 minimum-phase fast, 04 minimum-phase slow,
 *        05 apodizing fast (the Tone2's default), 07 hybrid fast, 08 brick-wall. 06 is reserved.
 *   The Tone2 keeps the choice itself. The filter works inside the DAC, after the player, so the
 *   music still arrives bit-perfect.
 * (Never send 4B 34 ..: those switch the Tone2's input, and switching away from I2S cuts the link.)
 *
 * While the Tone2 answers, it is the volume control: the player's own volume stays at 0 dB, so the
 * music stays bit-perfect. If it stops answering, the player's digital volume takes over again.
 */
#pragma once
#include <stdbool.h>

#define TONE2_PIN_TX    4
#define TONE2_PIN_RX    5
#define TONE2_STEPS     33

void tone2_start(void);              /* the serial port and its task */
void tone2_active(bool on);          /* ask the Tone2 for its volume (only while I2S is chosen) */
bool tone2_linked(void);             /* it answered recently */
int tone2_step(void);                /* the Tone2's step now, 1..33 (0: not known) */
bool tone2_muted(void);              /* muted from here */
int tone2_restore_step(void);        /* while muted: the step unmuting goes back to */
void tone2_set(int step, bool mute); /* step 1..33 */

bool tone2_filter_valid(int f);      /* 1-5, 7 or 8 */
int tone2_filter(void);              /* the DAC's filter now (0: not known yet, or not linked) */
bool tone2_set_filter(int f);        /* choose one; false if f isn't a filter or the Tone2 isn't linked */
