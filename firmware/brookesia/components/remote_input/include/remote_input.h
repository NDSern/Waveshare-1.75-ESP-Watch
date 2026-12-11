/* Remote text input from the phone.
 *
 * The phone types into whatever field the watch has open. Ops arrive on the
 * BLE host task and are queued here; the UI polls them on the LVGL task, so no
 * LVGL call ever happens off-task.
 *
 * No UI dependency, so the BLE component can push without pulling in LVGL.
 * Only one field can be the remote target at a time.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Write ops: [u8 op][args]. */
#define REMOTE_INPUT_INSERT 1
#define REMOTE_INPUT_BACKSPACE 2
#define REMOTE_INPUT_REPLACE 3
#define REMOTE_INPUT_SUBMIT 4
#define REMOTE_INPUT_CANCEL 5

#define REMOTE_INPUT_MAX_TEXT 200
#define REMOTE_INPUT_MAX_HINT 64
/* Ring depth: a phone keyboard sends one insert per keystroke. The queue lives
 * in PSRAM, so depth costs no internal RAM. */
#define REMOTE_INPUT_QUEUE 8

typedef struct {
    uint8_t op;
    uint16_t len;
    char text[REMOTE_INPUT_MAX_TEXT + 1];
} remote_input_op_t;

/* Registers the target-changed hook (called on the BLE task, so it must only
 * copy data). Pass NULL to clear. */
void remote_input_set_target_cb(void (*cb)(bool active, const char *hint));

/* Called by the UI when a field becomes the remote target, or NULL to clear.
 * `masked` tells the phone whether the field hides what it types. */
void remote_input_set_target(bool active, bool masked, const char *hint);

/* Copies the current target description for the notify. */
bool remote_input_get_target(bool *active, bool *masked, char *hint, size_t hint_cap);

/* Queues an op from the phone. Returns false when malformed or the queue is
 * full, so the GATT layer can reject the write. */
bool remote_input_push(const uint8_t *data, size_t len);

/* Pops the next op for the UI. Returns false when empty. */
bool remote_input_pop(remote_input_op_t *out);

/* Drops everything queued (target changed, or the field closed). */
void remote_input_clear(void);

#ifdef __cplusplus
}
#endif
