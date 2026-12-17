/* SPDX-License-Identifier: MIT */
#include "jlink_api.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Refuse to load a real probe library even if discovery finds one. */
static const char *mock_library_path(const char *path)
{
    if (path && strstr(path, "libjlinkarm")) {
        const char *mock = getenv("RTT_TEST_MOCK_LIBRARY");
        if (!mock)
            _exit(125);
        return mock;
    }
    return path;
}

#if defined(__APPLE__)
static void *mock_dlopen(const char *path, int mode)
{
    return dlopen(mock_library_path(path), mode);
}

__attribute__((used, section("__DATA,__interpose")))
static const struct {
    void *(*replacement)(const char *, int);
    void *(*original)(const char *, int);
} dlopen_interposition = {mock_dlopen, dlopen};
#elif defined(__linux__)
void *dlopen(const char *path, int mode)
{
    void *(*real_dlopen)(const char *, int) = dlsym(RTLD_NEXT, "dlopen");
    if (!real_dlopen)
        _exit(125);
    return real_dlopen(mock_library_path(path), mode);
}
#endif

static char pending_key;
static int fail_next_read;
static int shared_session;
static char shared_input[256];
static size_t shared_length;
static char shared_reply[320];

int JLINK_EMU_SelectByUSBSN(unsigned int serial)
{
    (void)serial;
    return 0;
}

const char *JLINK_Open(void)
{
    shared_session = getenv("RTT_TEST_SHARED") != NULL;
    fprintf(stderr, "TEST: fake probe opened\n");
    return getenv("RTT_TEST_OPEN_FAILURE") ? "TEST: simulated probe open failure" : NULL;
}

void JLINK_Close(void)
{
    fprintf(stderr, "TEST: fake probe closed\n");
}

int JLINK_GetSN(unsigned int *serial)
{
    *serial = 1234;
    return 0;
}

void JLINK_SetSpeed(unsigned int speed)
{
    (void)speed;
}

int JLINK_TIF_Select(int interface)
{
    (void)interface;
    return 0;
}

int JLINK_Connect(void)
{
    return 0;
}

int JLINK_ExecCommand(const char *command, char *result, int length)
{
    if (length > 0)
        result[0] = '\0';
    if (strncmp(command, "SetRTTAddr ", 11) == 0)
        fprintf(stderr, "TEST: %s\n", command);
    if (shared_session && strcmp(command, "SetRTTAddr 0x20002000") == 0)
        snprintf(shared_reply, sizeof(shared_reply), "new RTT address\n");
    return 0;
}

void JLINK_EMU_GetProductName(char *result, int length)
{
    if (length > 0)
        snprintf(result, (size_t)length, "RTT test probe");
}

int JLINK_RTTERMINAL_Control(enum rtt_cmd command, void *parameter)
{
    if (command == RTT_CMD_GET_NUM_BUF) {
        if (parameter && *(int *)parameter == RTT_DIRECTION_DOWN)
            fprintf(stderr, "TEST: RTT channels ready\n");
        return 2;
    }
    return 0;
}

int JLINK_RTTERMINAL_Write(int channel, const char *data, int length)
{
    (void)channel;
    if (shared_session && length > 0) {
        // One byte per call, with an echo to prove precisely when editing starts.
        const unsigned char byte = (unsigned char)data[0];
        fprintf(stderr, "TEST: typed %02x\n", byte);
        if (byte == '\r' || byte == '\n' || byte == 3) {
            shared_input[shared_length] = '\0';
            if (byte == 3)
                snprintf(shared_reply, sizeof(shared_reply), "\003^C\n");
            else
                snprintf(shared_reply, sizeof(shared_reply), "executed: %s\n", shared_input);
            shared_length = 0;
        } else if (shared_length < sizeof(shared_input) - 1) {
            shared_input[shared_length++] = (char)byte;
        }
        return 1;
    }
    if (length > 0) {
        if (data[0] == '!' && length > 1)
            length = 1; /* exercise partial writes by a short-lived child */
        pending_key = data[0];
        fprintf(stderr, "TEST: transmitted %02x\n", (unsigned char)pending_key);
    }
    return length;
}

int JLINK_RTTERMINAL_Read(int channel, char *result, int capacity)
{
    (void)channel;
    if (shared_session) {
        const size_t length = strlen(shared_reply);
        if (length > (size_t)capacity) return -1;
        memcpy(result, shared_reply, length);
        shared_reply[0] = '\0';
        return (int)length;
    }
    if (fail_next_read || pending_key == 'f') {
        fail_next_read = 0;
        pending_key = 0;
        fprintf(stderr, "TEST: injecting read failure\n");
        return -1;
    }
    const char *payload = NULL;
    switch (pending_key) {
        case 'k': payload = "RTT test complete line\n"; break;
        case 'p': payload = "RTT test partial tail"; break;
        case 'm': payload = "RTT read error: Connection may be lost, program will exit\n"; break;
        case '\003': payload = "\003"; break;
        case 'q':
            payload = "RTT test complete line\nRTT test partial tail";
            fail_next_read = 1;
            break;
    }
    pending_key = 0;
    if (!payload)
        return 0;
    size_t length = strlen(payload);
    if (length > (size_t)capacity)
        return -1;
    memcpy(result, payload, length);
    return (int)length;
}
