#include "devmgmt_status.h"

void devmgmt_status_sentences(const struct sxn_device_info *device, const char **first, const char **second)
{
    *second = "";
    switch (device->state)
    {
    case SXN_DEVICE_STARTED:
        *first = "This device is working properly.";
        if ((device->flags & SXN_DEVICE_FIRMWARE) != 0u)
        {
            *second = "It is used as the firmware set it up.";
        }
        return;
    case SXN_DEVICE_FAILED:
        if (device->reason == SXN_DEVICE_REASON_HOST_GAVE_UP)
        {
            *first = "This device is stopped after repeated driver failures.";
            *second = "The driver supervisor gave up restarting its userland host.";
            return;
        }
        *first = "This device cannot start.";
        *second = "Its driver gave up while starting it; the boot log says where.";
        return;
    case SXN_DEVICE_UNBOUND:
        switch (device->reason)
        {
        case SXN_DEVICE_REASON_BOOT_OPTION:
            *first = "No driver is using this device.";
            *second = "A boot option (nousb) kept the drivers away from it.";
            return;
        case SXN_DEVICE_REASON_UNSUPPORTED:
            *first = "No driver is using this device.";
            *second = "Its driver found nothing on it that it supports.";
            return;
        case SXN_DEVICE_REASON_START_FAILED:
            *first = "No driver is using this device.";
            *second = "Its driver gave up while starting it and gave everything back.";
            return;
        case SXN_DEVICE_REASON_CONFINEMENT_REQUIRED:
            *first = "This device was not started.";
            *second = "Confinement is required and no IOMMU is available.";
            return;
        default:
            *first = "No driver is using this device.";
            *second = "No built-in driver took it, or its class uses another device.";
            return;
        }
    case SXN_DEVICE_DISABLED:
        *first = "This device is disabled.";
        if (device->reason == SXN_DEVICE_REASON_DISABLED)
        {
            *second = "Disabled by an administrator.";
        }
        return;
    default:
        *first = "The state of this device is not known.";
        return;
    }
}
