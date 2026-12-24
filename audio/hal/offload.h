/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>

#include <hardware/audio.h>
#include <tinyalsa/asoundlib.h>

/* Moves the offload front end to other output devices, AUDIO_DEVICE_NONE detaches it. */
typedef void (*offload_route_t)(void *cookie, audio_devices_t devices);

bool offload_supports(const struct audio_config *config);

int offload_open_stream(int card, struct mixer *mixer, const struct audio_config *config,
                        offload_route_t route, void *cookie,
                        struct audio_stream_out **stream_out);
void offload_close_stream(struct audio_stream_out *stream);

bool offload_is_stream(const struct audio_stream_out *stream);
