// Linux text tools use one on-demand worker and one expiring, single-use target.
// No clipboard fallback or simulated input. A visible command must match an
// editor bound before the panel appeared. A hidden hotkey captures immediately.
#pragma once
#include "os_linux_ai_atspi.h"

enum { LIN_AX_REFUSED = 0, LIN_AX_QUEUED = 1, LIN_AX_DONE = 2, LIN_AX_UNCERTAIN = 3, LIN_AX_KEEP_ORIGINAL = 6 };

typedef struct {
    uint64_t host, seq, expires, not_before, progress;
    int task, status, replacement;
    bool delivered, dispatched, finished, anchor, sealed;
    LinAxSelection selection;
    char dst[LIN_AX_MAX_TEXT + 1];
} LinAxSlot;

static pthread_mutex_t lin_ax_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t lin_ax_cond = PTHREAD_COND_INITIALIZER;
static uint64_t lin_ax_serial;
static bool lin_ax_running;
static LinAxSlot lin_ax_slot;

static bool lin_ax_current(uint64_t seq) {
    pthread_mutex_lock(&lin_ax_lock);
    bool current = seq == lin_ax_slot.seq;
    if (current && lin_ax_slot.anchor) lin_ax_slot.progress = lin_ax_now();
    pthread_mutex_unlock(&lin_ax_lock);
    return current;
}

static bool lin_ax_dispatch(LinAxRequest *r) {
    // Linearization point. Once the irreversible call is committed, cancellation
    // and superseding captures must wait for its bounded acknowledgement.
    pthread_mutex_lock(&lin_ax_lock);
    bool send = lin_ax_slot.seq == r->seq && lin_ax_now() < r->deadline;
    if (send) lin_ax_slot.dispatched = true;
    pthread_mutex_unlock(&lin_ax_lock);
    return send;
}

static int lin_ax_replace(LinAxRequest *r, LinAxSlot *job) {
    LinAxSelection now = {0};
    bool verified = lin_ax_snapshot(r, &now, LIN_AX_REPLACE, &job->selection) == LIN_AX_READY && now.writable;
    explicit_bzero(&now, sizeof(now));
    LinAxObject field = {job->selection.owner, job->selection.field};
    if (!verified || gui2_linux_shell_is_headless(job->host) ||
        !lin_ax_still_selected(r, &job->selection) || !lin_ax_dispatch(r)) return LIN_AX_REFUSED;

    // One call to the pinned field. AT-SPI has no replace-range primitive.
    // Never send separate delete and insert operations.
    LIN_AX_REPLY(reply) = lin_ax_call(r, field, "org.a11y.atspi.EditableText",
                                      "SetTextContents", "b", "s", job->dst);
    int ok = 0;
    // A transport failure after dispatch is ambiguous. Never retry a write.
    if (!reply || lin_ax_api.read(reply, "b", &ok) <= 0) return LIN_AX_UNCERTAIN;
    if (!ok) return LIN_AX_REFUSED;
    if (!lin_ax_readback(r, &job->selection, job->dst, job->host)) return LIN_AX_UNCERTAIN;
    return job->selection.gtk4_view ? LIN_AX_KEEP_ORIGINAL : LIN_AX_DONE;
}

static void lin_ax_run(LinAxSlot *job) {
    LinAxRequest request = {.seq = job->seq, .deadline = lin_ax_now() + 900000};
    bool connected = lin_ax_connect_accessibility(&request);
    if (job->task != LIN_AX_REPLACE) {
        LinAxSelection captured = {0};
        const LinAxSelection *before = job->task == LIN_AX_HANDOFF ? &job->selection : NULL;
        job->status = connected ? lin_ax_snapshot(&request, &captured, job->task, before) : LIN_AX_UNSUPPORTED;
        if (request.timed_out) job->status = LIN_AX_TIMEOUT;
        if (job->status == LIN_AX_READY) job->selection = captured;
        else explicit_bzero(&job->selection, sizeof(job->selection));
        explicit_bzero(&captured, sizeof(captured));
    } else {
        job->replacement = connected ? lin_ax_replace(&request, job) : LIN_AX_REFUSED;
        job->finished = true;
        explicit_bzero(&job->selection, sizeof(job->selection));
        explicit_bzero(job->dst, sizeof(job->dst));
    }
    if (request.bus) lin_ax_api.close(request.bus);
}

static int lin_ax_wait_until(uint64_t us) {
    struct timespec until = {.tv_sec = (time_t)(us / 1000000), .tv_nsec = (long)(us % 1000000) * 1000};
    return pthread_cond_clockwait(&lin_ax_cond, &lin_ax_lock, CLOCK_MONOTONIC, &until);
}

static bool lin_ax_wait_for_focus(LinAxRequest *r, uint64_t delay) {
    uint64_t until = lin_ax_now() + delay;
    if (r->timed_out || until >= r->deadline) return false;
    pthread_mutex_lock(&lin_ax_lock);
    int rc = 0;
    while (lin_ax_slot.seq == r->seq && !rc) rc = lin_ax_wait_until(until);
    uint64_t host = lin_ax_slot.host;
    pthread_mutex_unlock(&lin_ax_lock);
    return rc == ETIMEDOUT && lin_ax_budget(r) && !gui2_linux_shell_is_headless(host);
}

static void *lin_ax_worker(void *unused) {
    (void)unused;
    pthread_mutex_lock(&lin_ax_lock);
    for (;;) {
        // Cancellation or a newer request wakes both waits, invalidating the
        // old generation. No accessibility queries run while the panel is up.
        while (!lin_ax_slot.task && lin_ax_slot.expires) {
            uint64_t us = lin_ax_slot.expires;
            if (lin_ax_now() >= us) {
                explicit_bzero(&lin_ax_slot, sizeof(lin_ax_slot));
                break;
            }
            lin_ax_wait_until(us);
        }
        if (!lin_ax_slot.task) break;
        if (lin_ax_slot.task == LIN_AX_HANDOFF && lin_ax_now() < lin_ax_slot.not_before) {
            lin_ax_wait_until(lin_ax_slot.not_before);
            continue;
        }
        LinAxSlot job = lin_ax_slot;
        lin_ax_slot.task = 0;
        pthread_mutex_unlock(&lin_ax_lock);

        lin_ax_run(&job);
        pthread_mutex_lock(&lin_ax_lock);
        uint64_t wake = 0;
        if (job.seq == lin_ax_slot.seq) {
            job.task = 0;
            if (job.status == LIN_AX_READY && !job.delivered) job.expires = lin_ax_now() + 90000000;
            else job.expires = 0;
            lin_ax_slot = job;
            if (!job.anchor) wake = job.host;
            else pthread_cond_broadcast(&lin_ax_cond);
        }
        explicit_bzero(&job, sizeof(job));
        pthread_mutex_unlock(&lin_ax_lock);
        if (wake) gui2_linux_shell_post_menu(wake, GUI2_MENU_CONTEXT_READY, 0);
        pthread_mutex_lock(&lin_ax_lock);
    }
    lin_ax_running = false;
    pthread_mutex_unlock(&lin_ax_lock);
    return NULL;
}

static bool lin_ax_queue_locked(int task) {
    lin_ax_slot.task = task;
    if (!lin_ax_running) {
        pthread_t worker;
        if (pthread_create(&worker, NULL, lin_ax_worker, NULL) != 0) {
            explicit_bzero(&lin_ax_slot, sizeof(lin_ax_slot));
            return false;
        }
        pthread_detach(worker);
        lin_ax_running = true;
    }
    pthread_cond_broadcast(&lin_ax_cond);
    return true;
}

static void lin_ax_discard_locked(void) {
    explicit_bzero(&lin_ax_slot, sizeof(lin_ax_slot));
    pthread_cond_broadcast(&lin_ax_cond);
}

static uint64_t lin_ax_begin_locked(uint64_t host, int task) {
    if (lin_ax_slot.dispatched) return 0;
    if (task != LIN_AX_HANDOFF) lin_ax_discard_locked();
    if (++lin_ax_serial == UINT64_MAX) lin_ax_serial = 1;
    lin_ax_slot.host = host;
    lin_ax_slot.seq = lin_ax_serial;
    lin_ax_slot.status = LIN_AX_PENDING;
    lin_ax_slot.expires = 0;
    lin_ax_slot.anchor = task == LIN_AX_ANCHOR;
    lin_ax_slot.sealed = false;
    // Give the compositor a turn to restore focus. The delay never authorizes
    // a target. A handoff must match the frozen anchor before GetText.
    lin_ax_slot.not_before = task == LIN_AX_HANDOFF ? lin_ax_now() + 75000 : 0;
    return lin_ax_queue_locked(task) ? lin_ax_serial : 0;
}

uint64_t switchblade_mac_ai_edit_capture(uint64_t host) {
    if (!host || gui2_linux_shell_is_headless(host)) return 0;
    pthread_mutex_lock(&lin_ax_lock);
    uint64_t seq = lin_ax_begin_locked(host, LIN_AX_CAPTURE);
    pthread_mutex_unlock(&lin_ax_lock);
    return seq;
}

// Allow a worker one 120 Hz frame to start. A deep GTK tree can span several
// frames under load. Wait only while it makes progress, never a bus timeout
// or a scan after the panel opens. The wait releases the lock, so recheck
// the generation before consuming or discarding the anchor.
static uint64_t lin_ax_seal_locked(LinAxSlot *s) {
    uint64_t seq = s->seq, start = lin_ax_now();
    while (s->seq == seq && s->status == LIN_AX_PENDING) {
        uint64_t deadline = start + 8000;
        if (s->progress + 18000 > deadline) deadline = s->progress + 18000;
        if (deadline > start + 72000) deadline = start + 72000;
        if (lin_ax_now() >= deadline) break;
        int rc = lin_ax_wait_until(deadline);
        if (rc && rc != ETIMEDOUT) break;
    }
    if (s->seq != seq) return 0;
    if (s->status != LIN_AX_READY || lin_ax_now() >= s->expires) {
        lin_ax_discard_locked();
        return 0;
    }
    s->sealed = true;
    return seq;
}

// 0 starts a metadata-only probe on summon. UINT64_MAX seals it before the
// panel appears. Never bind an editor by probing after presentation.
// A command activated in the panel passes the original token after hiding.
// Only a sealed single-use token can start a selection read after handoff.
uint64_t switchblade_mac_ai_selection_handoff(uint64_t host, uint64_t anchor) {
    if (!host || gui2_linux_shell_is_headless(host)) return 0;
    pthread_mutex_lock(&lin_ax_lock);
    uint64_t seq = 0;
    LinAxSlot *s = &lin_ax_slot;
    if (!anchor) {
        seq = lin_ax_begin_locked(host, LIN_AX_ANCHOR);
    } else if (s->host == host && s->anchor) {
        if (anchor == UINT64_MAX) {
            seq = lin_ax_seal_locked(s);
        } else if (s->seq == anchor) {
            if (s->sealed && lin_ax_now() < s->expires) seq = lin_ax_begin_locked(host, LIN_AX_HANDOFF);
            else lin_ax_discard_locked();
        }
    }
    pthread_mutex_unlock(&lin_ax_lock);
    return seq;
}

uint64_t switchblade_mac_ai_cancel_selection(uint64_t host, uint64_t seq) {
    pthread_mutex_lock(&lin_ax_lock);
    bool ok = host && seq && host == lin_ax_slot.host && seq == lin_ax_slot.seq &&
              !lin_ax_slot.dispatched && !lin_ax_slot.finished;
    if (ok) lin_ax_discard_locked();
    pthread_mutex_unlock(&lin_ax_lock);
    return ok;
}

uint64_t switchblade_mac_ai_edit_context(uint64_t host, uint8_t *buf, uint64_t cap) {
    if (!host || !buf || !cap) return 0;
    pthread_mutex_lock(&lin_ax_lock);
    int n = 0;
    LinAxSlot *slot = &lin_ax_slot;
    if (host == slot->host && !slot->anchor && !slot->delivered && (!slot->expires || lin_ax_now() < slot->expires)) {
        const LinAxSelection *s = &slot->selection;
        bool valid = slot->status == LIN_AX_READY;
        size_t len = valid ? strlen(s->text) : 0;
        n = snprintf((char *)buf, cap, "%d\t%u\t%s\t\t\t\t%zu\t%llu\n", slot->status, valid ? s->pid : 0,
                     valid ? s->exe : "", len, (unsigned long long)slot->seq);
        if (n > 0 && (uint64_t)n + len < cap) {
            if (len) memcpy(buf + n, s->text, len + 1);
            n += (int)len;
        } else {
            buf[0] = 0;
            n = 0;
        }
        if (n > 0 && slot->status != LIN_AX_PENDING) {
            slot->delivered = true;
            if (!s->writable) {
                explicit_bzero(&slot->selection, sizeof(slot->selection));
                slot->expires = 0;
                pthread_cond_broadcast(&lin_ax_cond);
            }
        }
    }
    pthread_mutex_unlock(&lin_ax_lock);
    return n > 0 && (uint64_t)n < cap ? (uint64_t)n : 0;
}

// Compose locally, after the guest has returned its answer. Bound the entire
// new buffer, not just the selection, so the receipt can check every byte.
static bool lin_ax_prepare_value(LinAxSlot *slot, const uint8_t *dst, size_t bytes) {
    const LinAxSelection *s = &slot->selection;
    size_t prefix = 0, suffix = 0;
    const char *tail = "";
    if (lin_ax_partial(s)) {
        if (!s->gtk4_view || !s->original[0]) return false;
        prefix = s->prefix_bytes;
        tail = s->original + prefix + strlen(s->text);
        suffix = strlen(tail);
    }
    if (prefix + bytes + suffix > LIN_AX_MAX_TEXT) return false;
    memcpy(slot->dst, s->original, prefix);
    memcpy(slot->dst + prefix, dst, bytes);
    memcpy(slot->dst + prefix + bytes, tail, suffix + 1);
    int32_t chars = lin_ax_text_chars(slot->dst, s->multiline);
    // GtkEntry can report success after truncating a longer value. AT-SPI
    // doesn't expose its maximum length, so the current count is all we know fits.
    if (!s->multiline && chars > s->total) return false;
    return chars > 0 && (!s->gtk4_view || chars <= LIN_AX_GTK4_MAX_CHARS);
}

uint64_t switchblade_mac_ai_replace_selection(uint64_t host, uint64_t seq, const uint8_t *src,
                                              uint64_t src_len, const uint8_t *dst, uint64_t dst_len) {
    if (!host || !seq || !src || !src_len || src_len > LIN_AX_MAX_TEXT ||
        !dst || !dst_len || dst_len > LIN_AX_MAX_TEXT || memchr(dst, 0, dst_len) ||
        (src_len == dst_len && !memcmp(src, dst, src_len)) || gui2_linux_shell_is_headless(host)) return LIN_AX_REFUSED;
    pthread_mutex_lock(&lin_ax_lock);
    LinAxSlot *slot = &lin_ax_slot;
    int result = LIN_AX_REFUSED;
    if (slot->host == host && slot->seq == seq && slot->delivered && !slot->replacement &&
        slot->selection.writable && lin_ax_now() < slot->expires &&
        strlen(slot->selection.text) == src_len && !memcmp(slot->selection.text, src, src_len)) {
        if (lin_ax_prepare_value(slot, dst, dst_len)) {
            slot->replacement = LIN_AX_QUEUED;
            if (lin_ax_queue_locked(LIN_AX_REPLACE)) result = LIN_AX_QUEUED;
        } else {
            explicit_bzero(slot->dst, sizeof(slot->dst));
        }
    }
    pthread_mutex_unlock(&lin_ax_lock);
    return (uint64_t)result;
}

uint64_t switchblade_mac_ai_replace_status(uint64_t host, uint64_t seq) {
    pthread_mutex_lock(&lin_ax_lock);
    int result = host && seq && host == lin_ax_slot.host && seq == lin_ax_slot.seq ?
                 lin_ax_slot.replacement : LIN_AX_REFUSED;
    pthread_mutex_unlock(&lin_ax_lock);
    return (uint64_t)result;
}
