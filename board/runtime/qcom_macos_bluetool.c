// SPDX-License-Identifier: BSD-2-Clause-Patent
// XPC bootstrap service for Q8B MT7925 H4 Bluetooth, adapted from
// UniXNU/QcaBluetooth (2e10ce0c) userland/BlueTool.c.
// HCI, pairing, keys and profiles remain in macOS bluetoothd.
#include <dispatch/dispatch.h>
#include <errno.h>
#include <os/log.h>
#include <stdint.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <xpc/xpc.h>

// Present in the target's BlueTool imports; the public SDK hides listeners.
extern xpc_connection_t qcom_macos_xpc_listener(const char *, dispatch_queue_t, uint64_t)
    __asm__("_xpc_connection_create_mach_service");

enum {
    MediaTekManufacturer = 70,
    ReadyWaitAttempts = 50,
    ReadyWaitStepUs = 100000,
};

static os_log_t logger;

static int query_ready(void)
{
    int value = EIO;
    size_t length = sizeof value;
    if (sysctlbyname("kern.q8b_bt_h4_ready", &value, &length, NULL, 0))
        return errno;
    return length == sizeof value ? value : EIO;
}

static int wait_ready(void)
{
    int status = query_ready();
    for (unsigned i = 0; status == EAGAIN && i < ReadyWaitAttempts; ++i) {
        usleep(ReadyWaitStepUs);
        status = query_ready();
    }
    return status;
}

static void handle(xpc_object_t message)
{
    if (xpc_get_type(message) != XPC_TYPE_DICTIONARY) return;
    xpc_object_t reply = xpc_dictionary_create_reply(message);
    if (!reply) return;
    const char *id = xpc_dictionary_get_string(message, "kMsgId");
    int status = ENOTSUP;
    if (id && !strcmp(id, "RunBuiltinScript")) {
        xpc_object_t args = xpc_dictionary_get_value(message, "kMsgArgs");
        const char *script = args && xpc_get_type(args) == XPC_TYPE_DICTIONARY
                                 ? xpc_dictionary_get_string(args, "script")
                                 : NULL;
        if (script && (!strcmp(script, "boot") || !strcmp(script, "init"))) {
            status = wait_ready();
        } else if (script && !strcmp(script, "deepsleep")) {
            status = query_ready();
            if (status == EAGAIN || status == ENETDOWN || status == ENOTSUP) status = 0;
        } else {
            status = EINVAL;
        }
        os_log(logger, "script %{public}s result %d", script ? script : "missing", status);
    } else {
        os_log(logger, "message %{public}s result %d", id ? id : "missing", status);
    }
    xpc_dictionary_set_int64(reply, "result", status ? 1 : 0);
    if (!status) {
        xpc_dictionary_set_int64(reply, "manufacturer", MediaTekManufacturer);
        xpc_dictionary_set_string(reply, "firmware", "MT7925");
    }
    if (id && !strcmp(id, "RunCommand"))
        xpc_dictionary_set_string(reply, "output", "Unsupported controller command");
    xpc_connection_t remote = xpc_dictionary_get_remote_connection(message);
    if (remote) xpc_connection_send_message(remote, reply);
    xpc_release(reply);
}

int main(void)
{
    logger = os_log_create("org.unixnu.q8b", "BlueTool");
    dispatch_queue_t queue = dispatch_queue_create("org.unixnu.QcomMacos.bluetool", DISPATCH_QUEUE_SERIAL);
    xpc_connection_t listener = qcom_macos_xpc_listener("com.apple.BlueTool", queue,
                                                 XPC_CONNECTION_MACH_SERVICE_LISTENER);
    if (!listener) return 1;
    xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
        if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
        xpc_connection_set_target_queue(peer, queue);
        xpc_connection_set_event_handler(peer, ^(xpc_object_t event) { handle(event); });
        xpc_connection_resume(peer);
    });
    xpc_connection_resume(listener);
    dispatch_main();
}
