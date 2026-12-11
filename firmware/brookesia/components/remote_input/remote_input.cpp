/* Remote text input â€” see remote_input.h. */
#include "remote_input.h"

#include <cstring>

#include "esp_heap_caps.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

namespace {

SemaphoreHandle_t s_lock = nullptr;
SemaphoreHandle_t init_lock()
{
    if (s_lock == nullptr) {
        s_lock = xSemaphoreCreateMutex();
    }
    return s_lock;
}

/* PSRAM, not .bss: 8 slots x ~204 bytes is 1.6 KB of internal RAM, which the
 * watch cannot spare (AIChats needs a 12 KB stack and is the first to fail). */
#define QUEUE_SLOTS 8
remote_input_op_t *s_queue = nullptr;
int s_head = 0;   /* read index */
int s_count = 0;  /* items queued */

remote_input_op_t *queue_alloc()
{
    if (s_queue == nullptr) {
        s_queue = static_cast<remote_input_op_t *>(
            heap_caps_malloc(QUEUE_SLOTS * sizeof(remote_input_op_t), MALLOC_CAP_SPIRAM));
    }
    return s_queue;
}

bool s_target_active = false;
bool s_target_masked = false;
char s_target_hint[REMOTE_INPUT_MAX_HINT + 1] = {};
void (*s_target_cb)(bool, const char *) = nullptr;

}  // namespace

void remote_input_set_target_cb(void (*cb)(bool active, const char *hint))
{
    s_target_cb = cb;
}

void remote_input_set_target(bool active, bool masked, const char *hint)
{
    SemaphoreHandle_t lock = init_lock();
    if (lock == nullptr) {
        return;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    s_target_active = active;
    s_target_masked = masked;
    const char *text = (hint != nullptr) ? hint : "";
    strncpy(s_target_hint, text, REMOTE_INPUT_MAX_HINT);
    s_target_hint[REMOTE_INPUT_MAX_HINT] = '\0';
    /* Ops queued for the previous field must not land in this one. */
    s_head = 0;
    s_count = 0;
    void (*cb)(bool, const char *) = s_target_cb;
    const bool was_active = active;
    char hint_copy[REMOTE_INPUT_MAX_HINT + 1];
    memcpy(hint_copy, s_target_hint, sizeof(hint_copy));
    xSemaphoreGive(lock);

    if (cb != nullptr) {
        cb(was_active, hint_copy);
    }
}

bool remote_input_get_target(bool *active, bool *masked, char *hint, size_t hint_cap)
{
    SemaphoreHandle_t lock = init_lock();
    if (lock == nullptr) {
        return false;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    if (active != nullptr) {
        *active = s_target_active;
    }
    if (masked != nullptr) {
        *masked = s_target_masked;
    }
    if (hint != nullptr && hint_cap > 0) {
        strncpy(hint, s_target_hint, hint_cap - 1);
        hint[hint_cap - 1] = '\0';
    }
    xSemaphoreGive(lock);
    return true;
}

bool remote_input_push(const uint8_t *data, size_t len)
{
    if (data == nullptr || len < 1) {
        return false;
    }
    const uint8_t op = data[0];
    switch (op) {
        case REMOTE_INPUT_INSERT:
        case REMOTE_INPUT_REPLACE: {
            if (len < 2) {
                return false;
            }
            const size_t text_len = len - 1;
            if (text_len > REMOTE_INPUT_MAX_TEXT) {
                return false;
            }
            break;
        }
        case REMOTE_INPUT_BACKSPACE:
            /* One optional byte of count; anything else is a no-op op. */
            break;
        case REMOTE_INPUT_SUBMIT:
        case REMOTE_INPUT_CANCEL:
            break;
        default:
            return false;
    }

    SemaphoreHandle_t lock = init_lock();
    if (lock == nullptr) {
        return false;
    }
    bool ok = false;
    xSemaphoreTake(lock, portMAX_DELAY);
    /* Dropping input aimed at no field is better than queuing it for later. */
    if (s_target_active && s_count < QUEUE_SLOTS && queue_alloc() != nullptr) {
        remote_input_op_t *slot = &s_queue[(s_head + s_count) % QUEUE_SLOTS];
        memset(slot, 0, sizeof(*slot));
        slot->op = op;
        slot->len = (uint16_t)(len - 1);
        if (len > 1) {
            memcpy(slot->text, data + 1, len - 1);
            slot->text[len - 1] = '\0';
        }
        s_count++;
        ok = true;
    }
    xSemaphoreGive(lock);
    return ok;
}

bool remote_input_pop(remote_input_op_t *out)
{
    if (out == nullptr) {
        return false;
    }
    SemaphoreHandle_t lock = init_lock();
    if (lock == nullptr) {
        return false;
    }
    bool ok = false;
    xSemaphoreTake(lock, portMAX_DELAY);
    if (s_count > 0 && s_queue != nullptr) {
        *out = s_queue[s_head];
        s_head = (s_head + 1) % QUEUE_SLOTS;
        s_count--;
        ok = true;
    }
    xSemaphoreGive(lock);
    return ok;
}

void remote_input_clear(void)
{
    SemaphoreHandle_t lock = init_lock();
    if (lock == nullptr) {
        return;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    s_head = 0;
    s_count = 0;
    xSemaphoreGive(lock);
}
