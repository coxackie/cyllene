#include "input.h"
#include "kernel.h"

#include <errno.h>
#include <poll.h>
#include <string.h>
#include <sys/eventfd.h>

#define MAX_TEXT (16u * 1024)

struct _CylleneInput {
    char *session, *execution, *id, *prompt;
    gboolean password;
};

CylleneInput *cyllene_input_ref(CylleneInput *input) { return g_atomic_rc_box_acquire(input); }
const char *cyllene_input_session(const CylleneInput *input) { return input->session; }
const char *cyllene_input_execution(const CylleneInput *input) { return input->execution; }
const char *cyllene_input_id(const CylleneInput *input) { return input->id; }
const char *cyllene_input_prompt(const CylleneInput *input) { return input->prompt; }
gboolean cyllene_input_password(const CylleneInput *input) { return input->password; }

static void input_clear(gpointer data)
{
    CylleneInput *input = data;
    g_free(input->session);
    g_free(input->execution);
    g_free(input->id);
    g_free(input->prompt);
}

void cyllene_input_unref(CylleneInput *input)
{
    if (input)
        g_atomic_rc_box_release_full(input, input_clear);
}

static void discard(char *value, gsize length)
{
    if (value) {
        explicit_bzero(value, length);
        g_free(value);
    }
}

static gboolean single_line(const char *value, gsize length)
{
    if (!value || length > MAX_TEXT || !g_utf8_validate(value, length, NULL))
        return FALSE;
    for (const char *p = value; p < value + length; p = g_utf8_next_char(p)) {
        gunichar c = g_utf8_get_char(p);
        if ((c >= '\n' && c <= '\r') || c == 0x85 || c == 0x2028 || c == 0x2029)
            return FALSE;
    }
    return TRUE;
}

static gboolean live(CyInputRun *run)
{
    return !g_cancellable_is_cancelled(run->cancel) && !g_cancellable_is_cancelled(run->interrupt) &&
           g_get_monotonic_time() < run->deadline;
}

gboolean cy_input_claim(CyMailbox *box, CylleneInput *input, gboolean dismiss,
                        char *value, gsize length, GError **error)
{
    if (!box || !input || (!dismiss && !single_line(value, length))) {
        discard(value, length);
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid input response");
        return FALSE;
    }
    gboolean accepted = FALSE;
    g_mutex_lock(&box->lock);
    CyInputRun *run = box->active;
    if (!run || run->input != input || !live(run)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Input is no longer active");
    } else if (!g_main_context_is_owner(g_task_get_context(run->task))) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Not on the input context");
    } else if (box->claimed) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PENDING, "Input already claimed");
    } else {
        /* Publish and wake atomically with respect to worker withdrawal. */
        box->value = g_steal_pointer(&value);
        box->length = length;
        box->claimed = TRUE;
        while (eventfd_write(box->fd, 1) < 0 && errno == EINTR) {}
        accepted = TRUE;
    }
    g_mutex_unlock(&box->lock);
    discard(value, length);
    return accepted;
}

/* Coalesce a withdrawn OPEN, a CLOSED and a possible next OPEN into a single
 * owner-context reconciliation. Completion runs this once more before the
 * user's callback, so even a starved context cannot reorder CLOSED and finish. */
void cy_input_dispatch(CyInputRun *run)
{
    CyMailbox *box = run->box;
    CylleneSession *session = g_task_get_source_object(run->task);
    g_mutex_lock(&box->lock);
    gboolean unchanged = box->active == run && run->shown == run->input;
    g_mutex_unlock(&box->lock);
    if (unchanged)
        return;
    if (run->shown) {
        g_autoptr(CylleneInput) previous = g_steal_pointer(&run->shown);
        run->policy.on_input(session, previous, CYLLENE_INPUT_CLOSED, run->data);
    }
    g_mutex_lock(&box->lock);
    if (box->active == run && live(run))
        run->shown = cyllene_input_ref(run->input);
    g_mutex_unlock(&box->lock);
    if (run->shown)
        run->policy.on_input(session, run->shown, CYLLENE_INPUT_OPEN, run->data);
}

static void withdraw(CyInputRun *run)
{
    if (run->source) {
        g_source_destroy(run->source);
        g_clear_pointer(&run->source, g_source_unref);
    }
}

static void notify(CyInputRun *run)
{
    withdraw(run);
    run->source = g_idle_source_new();
    g_task_attach_source(run->task, run->source, run->dispatch);
}

void cy_input_revoke(CyInputRun *run)
{
    if (!run || !run->input)
        return;
    CyMailbox *box = run->box;
    g_mutex_lock(&box->lock);
    gboolean published = box->active == run;
    box->active = NULL;
    char *value = g_steal_pointer(&box->value);
    gsize length = box->length;
    box->length = 0;
    box->claimed = FALSE;
    g_mutex_unlock(&box->lock);
    discard(value, length);
    eventfd_t count;
    while (eventfd_read(box->fd, &count) < 0 && errno == EINTR) {}
    g_clear_pointer(&run->input, cyllene_input_unref);
    g_clear_pointer(&run->header, g_free);
    if (published)
        notify(run);
}

void cy_input_end(CyInputRun *run)
{
    if (!run)
        return;
    cy_input_revoke(run);
    /* Leave the final close runnable during bounded shutdown. It retains the
     * task and is a no-op if completion has already flushed the presentation. */
    g_clear_pointer(&run->source, g_source_unref);
    for (guint i = 0; i < run->count; i++)
        g_free(run->seen[i]);
}

void cy_input_update(CyInputRun *run, const CyPending *p)
{
    if (!run || !run->input)
        return;
    if (p->idle || p->replied || p->interrupted || g_cancellable_is_cancelled(run->interrupt)) {
        cy_input_revoke(run);
    } else if (p->busy && !run->box->active && live(run)) {
        g_mutex_lock(&run->box->lock);
        run->box->active = run;
        g_mutex_unlock(&run->box->lock);
        notify(run);
    }
}

gboolean cy_input_route(CyInputRun *run, CylleneKernel *kernel, const CyPending *p,
                        const CyMessage *m, gint64 deadline, GError **error)
{
    if (!run || p->idle || p->replied || p->interrupted || m->loss ||
        g_cancellable_is_cancelled(run->interrupt) ||
        g_strcmp0(cy_string(m->parent, "session"), p->session) ||
        g_strcmp0(cy_string(m->parent, "msg_id"), p->request))
        return TRUE;
    const char *type = cy_string(m->header, "msg_type");
    if (type && !g_str_equal(type, "input_request"))
        return TRUE;
    const char *id = cy_string(m->header, "msg_id");
    if (id && g_strv_contains((const char *const *)run->seen, id))
        return TRUE;
    const char *sender = cy_string(m->header, "session");
    const char *prompt = cy_string(m->content, "prompt");
    JsonNode *password = m->content ? json_object_get_member(m->content, "password") : NULL;
    if (!type || !id || !*id || strlen(id) > 1024 || g_str_equal(id, p->request) ||
        !g_utf8_validate(id, -1, NULL) || !sender || !*sender || !m->metadata ||
        m->n_buffers || m->size > CY_MAX_INPUT_MESSAGE || strlen(m->header_json) > MAX_TEXT ||
        !prompt || strlen(prompt) > MAX_TEXT || !g_utf8_validate(prompt, -1, NULL) ||
        !password || json_node_get_value_type(password) != G_TYPE_BOOLEAN ||
        run->input || run->count == G_N_ELEMENTS(run->seen) - 1) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Invalid or conflicting input request");
        return FALSE;
    }
    run->seen[run->count++] = g_strdup(id);
    CylleneInput *input = run->input = g_atomic_rc_box_new(CylleneInput);
    input->session = g_strdup(p->session);
    input->execution = g_strdup(p->request);
    input->id = g_strdup(id);
    input->prompt = g_strdup(prompt);
    input->password = json_node_get_boolean(password);
    run->header = g_strdup(m->header_json);
    guint ms = run->policy.input_timeout_ms;
    run->deadline = MIN(deadline, g_get_monotonic_time() + (gint64)(ms ? ms : 120000) * 1000);
    cy_kernel_observe(kernel, input->password ? CYLLENE_OBSERVED_PASSWORD : CYLLENE_OBSERVED_INPUT);
    return TRUE;
}

/* Encode directly into one fixed allocation: no reallocations or unwipeable
 * JSON-GLib copies of the answer. UTF-8 and length were checked at admission. */
static char *encode(const char *value, gsize length)
{
    static const char hex[] = "0123456789abcdef";
    char *body = g_malloc(6 * length + 16);
    char *p = stpcpy(body, "{\"value\":\"");
    for (gsize i = 0; i < length; i++) {
        guchar c = value[i];
        if (c < 32) {
            p = stpcpy(p, "\\u00");
            *p++ = hex[c >> 4];
            *p++ = hex[c & 15];
        } else {
            if (c == '"' || c == '\\')
                *p++ = '\\';
            *p++ = c;
        }
    }
    strcpy(p, "\"}");
    return body;
}

gboolean cy_input_respond(CyInputRun *run, CyWire *wire, CyProcess *process, gboolean *interrupt, GError **error)
{
    CyMailbox *box = run->box;
    g_mutex_lock(&box->lock);
    g_assert(box->active == run && box->claimed);
    char *value = g_steal_pointer(&box->value);
    gsize length = box->length;
    g_mutex_unlock(&box->lock);
    char *body = value ? encode(value, length) : NULL;
    discard(value, length);
    g_autofree char *id = g_uuid_string_random();
    struct pollfd child = { process->pidfd, POLLIN, 0 };
    int rc;
    do {
        rc = poll(&child, 1, 0);
    } while (rc < 0 && errno == EINTR);
    gboolean ok = FALSE;
    if (rc > 0 && (child.revents & POLLIN))
        cy_process_unexpected_exit(process, error);
    else if (rc != 0)
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Kernel unavailable during input");
    else if (g_get_monotonic_time() >= run->deadline)
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "Kernel input timed out");
    else if (!g_cancellable_set_error_if_cancelled(run->cancel, error)) {
        *interrupt = !body || g_cancellable_is_cancelled(run->interrupt);
        ok = *interrupt || cy_wire_send_full(wire, CY_STDIN, id, "input_reply", run->header,
                                            body, "{}", NULL, 0, error);
    }
    if (body)
        discard(body, strlen(body));
    cy_input_revoke(run);
    return ok;
}
