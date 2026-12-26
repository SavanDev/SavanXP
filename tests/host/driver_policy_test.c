/*
 * driver_policy_test.c -- Host tests for Device Manager status-text matrix
 * (system/devmgmt/devmgmt_status.c) and driverd exponential backoff/give-up
 * supervision policy (system/driverd/driverd_policy.h).
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "abi/savanxp_native_abi.h"
#include "devmgmt_status.h"
#include "driverd_policy.h"

static int g_failures = 0;

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "driver_policy_test:%d: FAILED: %s\n", __LINE__, #expr); \
        ++g_failures; \
    } \
} while (0)

static void test_devmgmt_status_matrix(void) {
    struct sxn_device_info dev;
    const char* first = NULL;
    const char* second = NULL;

    /* STARTED: normal vs firmware-configured. */
    memset(&dev, 0, sizeof(dev));
    dev.state = SXN_DEVICE_STARTED;
    devmgmt_status_sentences(&dev, &first, &second);
    CHECK(strstr(first, "working properly") != NULL);
    CHECK(second[0] == '\0');

    dev.flags = SXN_DEVICE_FIRMWARE;
    devmgmt_status_sentences(&dev, &first, &second);
    CHECK(strstr(first, "working properly") != NULL);
    CHECK(strstr(second, "firmware") != NULL);

    /* FAILED: generic vs HOST_GAVE_UP (must be reachable under FAILED, not UNBOUND). */
    memset(&dev, 0, sizeof(dev));
    dev.state = SXN_DEVICE_FAILED;
    dev.reason = SXN_DEVICE_REASON_START_FAILED;
    devmgmt_status_sentences(&dev, &first, &second);
    CHECK(strstr(first, "cannot start") != NULL);
    CHECK(strstr(second, "boot log") != NULL);

    dev.reason = SXN_DEVICE_REASON_HOST_GAVE_UP;
    devmgmt_status_sentences(&dev, &first, &second);
    CHECK(strstr(first, "repeated driver failures") != NULL);
    CHECK(strstr(second, "supervisor gave up") != NULL);

    /* DISABLED: generic vs DISABLED reason (must be reachable under DISABLED, not UNBOUND). */
    memset(&dev, 0, sizeof(dev));
    dev.state = SXN_DEVICE_DISABLED;
    dev.reason = SXN_DEVICE_REASON_NONE;
    devmgmt_status_sentences(&dev, &first, &second);
    CHECK(strstr(first, "disabled") != NULL);
    CHECK(second[0] == '\0');

    dev.reason = SXN_DEVICE_REASON_DISABLED;
    devmgmt_status_sentences(&dev, &first, &second);
    CHECK(strstr(first, "disabled") != NULL);
    CHECK(strstr(second, "administrator") != NULL);

    /* UNBOUND: every reason variant produces a distinct non-empty message. */
    memset(&dev, 0, sizeof(dev));
    dev.state = SXN_DEVICE_UNBOUND;
    dev.reason = SXN_DEVICE_REASON_BOOT_OPTION;
    devmgmt_status_sentences(&dev, &first, &second);
    CHECK(strstr(second, "nousb") != NULL);

    dev.reason = SXN_DEVICE_REASON_UNSUPPORTED;
    devmgmt_status_sentences(&dev, &first, &second);
    CHECK(strstr(second, "supports") != NULL);

    dev.reason = SXN_DEVICE_REASON_START_FAILED;
    devmgmt_status_sentences(&dev, &first, &second);
    CHECK(strstr(second, "gave everything back") != NULL);

    dev.reason = SXN_DEVICE_REASON_CONFINEMENT_REQUIRED;
    devmgmt_status_sentences(&dev, &first, &second);
    CHECK(strstr(second, "IOMMU") != NULL);

    dev.reason = SXN_DEVICE_REASON_NOT_CLAIMED;
    devmgmt_status_sentences(&dev, &first, &second);
    CHECK(strstr(second, "No built-in driver") != NULL);

    /* Unknown state falls back safely. */
    memset(&dev, 0, sizeof(dev));
    dev.state = 99u;
    devmgmt_status_sentences(&dev, &first, &second);
    CHECK(strstr(first, "not known") != NULL);
}

static void test_driverd_backoff_policy(void) {
    uint32_t rapid = 0u;
    struct driverd_restart_decision d;

    /* Rapid non-zero exits escalate exponentially: 50, 100, 200, 400, then give up at 5. */
    d = driverd_on_host_exit(&rapid, 10000000ull, 1);
    CHECK(!d.give_up && rapid == 1u && d.backoff_ms == 50L);

    d = driverd_on_host_exit(&rapid, 10000000ull, 2);
    CHECK(!d.give_up && rapid == 2u && d.backoff_ms == 100L);

    d = driverd_on_host_exit(&rapid, 10000000ull, 2);
    CHECK(!d.give_up && rapid == 3u && d.backoff_ms == 200L);

    d = driverd_on_host_exit(&rapid, 10000000ull, 2);
    CHECK(!d.give_up && rapid == 4u && d.backoff_ms == 400L);

    /* A long healthy run (>= RAPID_WINDOW_NS) resets the counter and base backoff (25 ms). */
    d = driverd_on_host_exit(&rapid, DRIVERD_RAPID_WINDOW_NS, 1);
    CHECK(!d.give_up && rapid == 0u && d.backoff_ms == 25L);

    /* A clean exit (status 0) even inside the window resets the counter. */
    d = driverd_on_host_exit(&rapid, 1000000ull, 1);
    CHECK(!d.give_up && rapid == 1u && d.backoff_ms == 50L);
    d = driverd_on_host_exit(&rapid, 1000000ull, 0);
    CHECK(!d.give_up && rapid == 0u && d.backoff_ms == 25L);

    /* 5 consecutive rapid failures trigger give_up. */
    for (unsigned i = 1u; i < DRIVERD_MAX_RAPID_FAILURES; ++i) {
        d = driverd_on_host_exit(&rapid, 1000000ull, 1);
        CHECK(!d.give_up && rapid == i && d.backoff_ms == (DRIVERD_BASE_BACKOFF_MS << i));
    }
    d = driverd_on_host_exit(&rapid, 1000000ull, 1);
    CHECK(d.give_up && rapid == DRIVERD_MAX_RAPID_FAILURES && d.backoff_ms == 0L);
}

int main(void) {
    test_devmgmt_status_matrix();
    test_driverd_backoff_policy();
    if (g_failures != 0) {
        fprintf(stderr, "driver_policy_test: %d failure(s)\n", g_failures);
        return 1;
    }
    puts("driver_policy_test: ok");
    return 0;
}
