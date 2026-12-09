/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef VOICE_ACDB_H
#define VOICE_ACDB_H

#include <stdbool.h>
#include <stdint.h>

void voice_acdb_init(void);
void voice_acdb_deinit(void);
void voice_acdb_send_cal(uint32_t tx_acdb_id, uint32_t rx_acdb_id, bool apply_now);
int voice_acdb_set_volume(float volume);
int voice_acdb_set_mic_mute(bool mute);

#endif /* VOICE_ACDB_H */
