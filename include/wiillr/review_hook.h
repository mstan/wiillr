/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef WIILLR_REVIEW_HOOK_H
#define WIILLR_REVIEW_HOOK_H
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
struct CPUState;
typedef int (*WiiReviewHookBody)(struct CPUState*,uint32_t);
typedef bool (*WiiReviewHookClassifier)(const struct CPUState*,uint32_t,WiiReviewHookBody);
/* The title supplies only its exact body/address/profile classification.
 * Registration and calls belong to the serial machine-owner thread. */
void wii_review_hook_classifier(WiiReviewHookClassifier);
bool wii_review_hook_classifier_registered(void);
/* Bracket one synchronous host hook body, never a guest continuation. */
int wii_review_hook_call(struct CPUState*,uint32_t,WiiReviewHookBody);
#ifdef __cplusplus
}
#endif
#endif
