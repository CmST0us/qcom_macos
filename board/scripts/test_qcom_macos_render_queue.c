// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the generated client with a stationary renderer. The real MPS
// test covers pixel transfer, while this test controls completion ordering.
#include <assert.h>
#include "client.c"

static struct RenderChannel channel;
static _Atomic bool finished;

static void *allocate_buffer(void *queue) {
    void *result = xm2v_command_buffer_new(queue);
    atomic_store(&finished, true);
    return result;
}

static void *commit_buffer(void *buffer) {
    assert(xm2v_command_buffer_commit(buffer));
    atomic_store(&finished, true);
    return buffer;
}

static pthread_t blocked_thread(void *(*operation)(void *), void *argument) {
    unsigned long before = __atomic_load_n(&xm2v_qcom_macos_throttles, __ATOMIC_RELAXED);
    atomic_store(&finished, false);
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, operation, argument));
    while (__atomic_load_n(&xm2v_qcom_macos_throttles, __ATOMIC_RELAXED) == before)
        usleep(1000);
    assert(!atomic_load(&finished));
    return thread;
}

static void reply(Xm2vCommandBuffer *buffer, uint64_t status) {
    struct xh *handle = (struct xh *)buffer;
    uint64_t message[] = {status, 0};
    xr_took_status_id(handle->id, handle->serial, (uint8_t *)message, sizeof message);
}

static Xm2vCommandBuffer *submit(Xm2vQueue *queue) {
    Xm2vCommandBuffer *buffer = xm2v_command_buffer_new(queue);
    assert(buffer && xm2v_command_buffer_commit(buffer));
    return buffer;
}

int main(void) {
    alarm(10);
    outgoing = &channel.commands;
    incoming = &channel.replies;
    xr_out = malloc(XR_OUT);
    Xm2vQueue *first = (Xm2vQueue *)xr_new(K_Xm2vQueue, NULL);
    Xm2vQueue *other = (Xm2vQueue *)xr_new(K_Xm2vQueue, NULL);
    Xm2vCommandBuffer *buffers[4];
    void *result = NULL;

    // A full queue cannot prevent work on a second queue. Exercise all
    // retirement paths with protocol IDs reused between iterations.
    for (unsigned outcome = 0; outcome < 3; ++outcome) {
        for (unsigned i = 0; i < 3; ++i) buffers[i] = submit(first);
        pthread_t thread = blocked_thread(allocate_buffer, first);
        Xm2vCommandBuffer *independent = submit(other);
        reply(independent, 4);
        xm2v_command_buffer_release(independent);
        assert(!atomic_load(&finished));
        if (outcome == 2) {
            xm2v_command_buffer_release(buffers[0]);
            buffers[0] = NULL;
        } else {
            reply(buffers[0], outcome ? 5 : 4);
        }
        assert(!pthread_join(thread, &result) && result);
        xm2v_command_buffer_release(result);
        for (unsigned i = 0; i < 3; ++i) xm2v_command_buffer_release(buffers[i]);
        assert(!xr_inflight);
    }

    for (unsigned i = 0; i < 4; ++i) buffers[i] = xm2v_command_buffer_new(first);
    for (unsigned i = 0; i < 3; ++i) assert(xm2v_command_buffer_commit(buffers[i]));
    pthread_t thread = blocked_thread(commit_buffer, buffers[3]);
    reply(buffers[1], 4);
    assert(!pthread_join(thread, &result) && result == buffers[3]);
    for (unsigned i = 0; i < 4; ++i) xm2v_command_buffer_release(buffers[i]);
    assert(!xr_inflight && xm2v_qcom_macos_peak_inflight == 3);

    // An event-dependent submission must let its signal producer proceed.
    buffers[0] = xm2v_command_buffer_new(first);
    Xm2vEvent *event = (Xm2vEvent *)xr_new(K_Xm2vEvent, NULL);
    assert(xm2v_command_buffer_encode_wait_event(buffers[0], event, 1));
    assert(xm2v_command_buffer_commit(buffers[0]));
    for (unsigned i = 1; i < 4; ++i) buffers[i] = submit(first);
    for (unsigned i = 0; i < 4; ++i) xm2v_command_buffer_release(buffers[i]);
    xm2v_event_release(event);

    for (unsigned i = 0; i < 3; ++i) buffers[i] = submit(first);
    thread = blocked_thread(allocate_buffer, first);
    xr_dead = true;
    assert(!pthread_join(thread, &result) && !result);
    for (unsigned i = 0; i < 3; ++i) xm2v_command_buffer_release(buffers[i]);
    assert(!xr_inflight);
    puts("PASS: independent queues, retirement, batch commits, events, disconnection");
    return 0;
}
