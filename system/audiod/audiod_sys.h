#pragma once

/* What audiod asks of the system, over SUN: the clock, a sleep, its log on
 * standard error, the PCM device and the UDP socket of the compatibility
 * transport. The mixer itself makes no system call; everything it needs goes
 * through here or through sxn.h directly. */

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "abi/savanxp_abi.h"
#include "sxn/sxn.h"

/* Where audiod is installed: it starts itself again as its save worker. */
#define AUDIOD_IMAGE_PATH "/system/audiod.sxe"

static long g_audiod_sleep_event = -1;

static uint64_t audiod_now_ms(void) {
    return sxn_clock_ns() / 1000000ull;
}

/* One event nobody sets: waiting on it with a timeout is a sleep. */
static void audiod_sleep_ms(unsigned long ms) {
    if (g_audiod_sleep_event < 0) {
        g_audiod_sleep_event = sxn_event_create(SXN_EVENT_MANUAL_RESET);
    }
    if (g_audiod_sleep_event >= 0) {
        (void)sxn_wait_one(g_audiod_sleep_event, (long)ms);
    }
}

/* A line for the log: standard error, the text console init hands down. */
static void audiod_print(const char* format, ...) __attribute__((format(printf, 1, 2)));
static void audiod_print(const char* format, ...) {
    char line[256];
    va_list arguments;
    int length;

    va_start(arguments, format);
    length = vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    if (length <= 0) {
        return;
    }
    if ((size_t)length >= sizeof(line)) {
        length = (int)sizeof(line) - 1;
    }
    (void)sxn_write(2, line, (unsigned long)length);
}

static const char* audiod_error(long result) {
    return strerror(result < 0 ? (int)-result : (int)result);
}

/* /dev/audio0 is duplex: playback by writing, capture through its controls,
 * with an owner for each direction kept by the driver. */
static long audiod_audio_open(void) {
    return sxn_open_device("audio0", SXN_DEVICE_READ | SXN_DEVICE_WRITE);
}

static long audiod_audio_get_info(long device, struct savanxp_audio_info* info) {
    return sxn_device_control(device, AUDIO_IOC_GET_INFO, (unsigned long)(uintptr_t)info);
}

static long audiod_audio_get_volume(long device) {
    return sxn_device_control(device, AUDIO_IOC_GET_VOLUME, 0);
}

static long audiod_audio_set_volume(long device, int volume) {
    return sxn_device_control(device, AUDIO_IOC_SET_VOLUME, (unsigned long)volume);
}

static long audiod_audio_get_muted(long device) {
    return sxn_device_control(device, AUDIO_IOC_GET_MUTED, 0);
}

static long audiod_audio_set_muted(long device, int muted) {
    return sxn_device_control(device, AUDIO_IOC_SET_MUTED, (unsigned long)muted);
}

static long audiod_sendto(long socket, const void* bytes, size_t count, const struct sxn_ipv4_endpoint* to) {
    return sxn_socket_sendto(socket, bytes, (unsigned long)count, to);
}

/* A SUN socket never blocks: with `timeout_ms` above 0 the datagram is waited
 * for that long, as the POSIX recvfrom's timeout did; 0 only takes what is
 * already there. -EAGAIN or -ETIMEDOUT when nothing came. */
static long audiod_recvfrom(long socket, void* bytes, size_t capacity, struct sxn_ipv4_endpoint* from,
                            unsigned long timeout_ms) {
    long got = sxn_socket_recvfrom(socket, bytes, (unsigned long)capacity, from);
    if (got == -SAVANXP_EAGAIN && timeout_ms > 0) {
        struct sxn_io_interest interest;
        interest.handle = (int32_t)socket;
        interest.interests = SXN_IO_READ | SXN_IO_ERROR;
        got = sxn_wait_io(&interest, 1, (long)timeout_ms);
        if (got < 0) {
            return got;
        }
        got = sxn_socket_recvfrom(socket, bytes, (unsigned long)capacity, from);
    }
    return got;
}
