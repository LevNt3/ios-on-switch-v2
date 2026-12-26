// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

int switch_audio_publish(void);
void switch_audio_suspend(void);
void switch_audio_resume(void);
void switch_audio_resume_mode(bool darkWake);
void switch_audio_shutdown(void);
void switch_display_audio_suspend(void);
void switch_display_audio_shutdown(void);

#ifdef __cplusplus
}
#endif
