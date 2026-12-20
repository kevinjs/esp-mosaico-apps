// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Starts the classic Bluetooth profile chain as an audio sink.
 *
 * The phone is the source: it discovers "Mosaico Rhythm", connects A2DP and
 * streams; decoded PCM is handed to app_audio, which owns the codec and the
 * spectrum. The stack brings itself up on its own task, so this returns before
 * the radio is ready. Idempotent. */
esp_err_t app_bt_audio_start(void);

/** Blocks until the Bluetooth stack init (controller, PHY init and Bluedroid)
 * has finished or `timeout_ms` elapsed. Returns true when the stack is up.
 * The caller may repeat the wait; a failed init signals readiness too so a
 * broken radio never stalls startup forever. */
bool app_bt_audio_wait_ready(uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
