// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * Fydetab Duo bootstrap for the iPadOS 17.7.11 (21H461) BlueTool XPC ABI.
 * Listener based on UniXNU/QcaBluetooth, userland/BlueTool.c.
 * Copyright (c) 2026, UniXNU contributors. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 * Subject to the terms and conditions of this license, each copyright holder
 * and contributor hereby grants to those receiving rights under this license
 * a perpetual, worldwide, non-exclusive, no-charge, royalty-free, irrevocable
 * (except for failure to satisfy the conditions of this license) patent
 * license to make, have made, use, offer to sell, sell, import, and otherwise
 * transfer this software, where such license applies only to those patent
 * claims, already acquired or hereafter acquired, licensable by such copyright
 * holder or contributor that are necessarily infringed by:
 *
 * (a) their Contribution(s) (the licensed copyrights of copyright holders and
 *     non-copyrightable additions of contributors, in source or binary form)
 *     alone; or
 *
 * (b) combination of their Contribution(s) with the work of authorship to
 *     which such Contribution(s) was added by such copyright holder or
 *     contributor, if, at the time the Contribution is added, such addition
 *     causes such combination to be necessarily infringed. The patent license
 *     shall not apply to any other combinations which include the
 *     Contribution.
 *
 * Except as expressly stated above, no rights or licenses from any copyright
 * holder or contributor is granted under this license, whether expressly, by
 * implication, estoppel or otherwise.
 *
 * DISCLAIMER
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */
#include <dispatch/dispatch.h>
#include <errno.h>
#include <os/log.h>
#include <stdint.h>
#include <string.h>
#include <sys/sysctl.h>

#if __has_include(<xpc/xpc.h>)
#include <xpc/xpc.h>
#else
// iPhoneOS16.5.sdk ships these libSystem symbols without the XPC headers.
// C declarations match xpc/xpc.h and xpc/connection.h in the Darwin SDK.
typedef void *xpc_object_t;
typedef struct _xpc_connection_s *xpc_connection_t;
typedef const struct _xpc_type_s *xpc_type_t;
typedef void (^xpc_handler_t)(xpc_object_t);
extern const struct _xpc_type_s _xpc_type_connection, _xpc_type_dictionary;
#define XPC_TYPE_CONNECTION (&_xpc_type_connection)
#define XPC_TYPE_DICTIONARY (&_xpc_type_dictionary)
#define XPC_CONNECTION_MACH_SERVICE_LISTENER (1 << 0)
extern xpc_type_t xpc_get_type(xpc_object_t);
extern void xpc_release(xpc_object_t);
extern xpc_object_t xpc_dictionary_create_reply(xpc_object_t);
extern xpc_object_t xpc_dictionary_get_value(xpc_object_t, const char *);
extern const char *xpc_dictionary_get_string(xpc_object_t, const char *);
extern void xpc_dictionary_set_int64(xpc_object_t, const char *, int64_t);
extern void xpc_dictionary_set_string(xpc_object_t, const char *, const char *);
extern xpc_connection_t xpc_connection_create_mach_service(const char *, dispatch_queue_t, uint64_t);
extern void xpc_connection_set_target_queue(xpc_connection_t, dispatch_queue_t);
extern void xpc_connection_set_event_handler(xpc_connection_t, xpc_handler_t);
extern void xpc_connection_resume(xpc_connection_t);
extern void xpc_connection_send_message(xpc_connection_t, xpc_object_t);
#endif

// The driver owns power, firmware download and UART9. Its read-only status
// query waits for completion. No client can supply firmware, an address or HCI.
static int controller_status(void) {
    int status = -1;
    size_t size = sizeof(status);
    if (sysctlbyname("kern.fydetab_bt_boot", &status, &size, NULL, 0) != 0)
        return errno ? errno : EIO;
    if (size != sizeof(status)) return EIO;
    if (status == -1) return EINPROGRESS;
    return status < 0 ? EIO : status;
}

static int fill_reply(xpc_object_t message, xpc_object_t reply) {
    const char *id = xpc_dictionary_get_string(message, "kMsgId");
    int error = ENOTSUP;
    if (id && !strcmp(id, "RunBuiltinScript")) {
        xpc_object_t args = xpc_dictionary_get_value(message, "kMsgArgs");
        const char *script = args && xpc_get_type(args) == XPC_TYPE_DICTIONARY
                           ? xpc_dictionary_get_string(args, "script") : NULL;
        if (script && (!strcmp(script, "boot") || !strcmp(script, "init") ||
                       !strcmp(script, "deepsleep")))
            error = controller_status();
        else
            error = EINVAL;
    } else if (id && !strcmp(id, "RunCommand")) {
        xpc_dictionary_set_string(reply, "output", "Unsupported controller command");
    }

    char firmware[128] = {0};
    if (!error) {
        size_t size = sizeof(firmware);
        if (sysctlbyname("kern.fydetab_bt_firmware", firmware, &size, NULL, 0) != 0 ||
            !size || size > sizeof(firmware) || firmware[size - 1] != '\0')
            firmware[0] = '\0';
    }
    // 21H461 gives status 10 and 13 special meanings. Never send raw errno.
    // Manufacturer is a module vendor tag. Unknown is 0. Firmware is optional.
    xpc_dictionary_set_int64(reply, "result", error ? 1 : 0);
    xpc_dictionary_set_int64(reply, "manufacturer", 0);
    xpc_dictionary_set_string(reply, "firmware", firmware);
    return error;
}

int main(int argc, char **argv) {
    if (argc != 2 || strcmp(argv[1], "-R")) return 1;
    dispatch_queue_t queue = dispatch_queue_create("org.unixnu.fydetab.bt", DISPATCH_QUEUE_SERIAL);
    if (!queue) return 1;
    xpc_connection_t listener = xpc_connection_create_mach_service(
        "com.apple.BlueTool", queue, XPC_CONNECTION_MACH_SERVICE_LISTENER);
    if (!listener) return 1;
    xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
        if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
        xpc_connection_set_target_queue(peer, queue);
        xpc_connection_set_event_handler(peer, ^(xpc_object_t event) {
            if (xpc_get_type(event) != XPC_TYPE_DICTIONARY) return;
            xpc_object_t reply = xpc_dictionary_create_reply(event);
            if (!reply) return;
            int error = fill_reply(event, reply);
            if (error) os_log_error(OS_LOG_DEFAULT, "fydetab-bt bootstrap error %d", error);
            xpc_connection_send_message(peer, reply);
            xpc_release(reply);
        });
        xpc_connection_resume(peer);
    });
    xpc_connection_resume(listener);
    dispatch_main();
}
