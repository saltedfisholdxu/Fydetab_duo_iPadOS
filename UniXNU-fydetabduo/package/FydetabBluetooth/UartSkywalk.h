// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
void fydetab_sk_begin(void);
void fydetab_sk_progress(void);
int fydetab_sk_prelaunch(void);
int fydetab_sk_register(uint32_t baud);
void fydetab_sk_result(int error, const char *firmware);
void fydetab_sk_resetting(void);
// Zero means no live session. A generation change invalidates any local bytes.
uint32_t fydetab_sk_session(void);
uint32_t fydetab_sk_rx(uint32_t session, const uint8_t *bytes, uint32_t count);
uint32_t fydetab_sk_tx(uint32_t session, uint8_t *bytes, uint32_t capacity);
#ifdef __cplusplus
}
#endif
