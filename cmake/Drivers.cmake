# SDF Driver Mode Lists (F5 of docs/roadmaps/open/DRIVER_FRAMEWORK_ROADMAP.md).
#
# Each SDF driver is compiled unchanged for the kernel host (TKD) or the user
# host (IUD). Promoting a driver from IUD to TKD (or demoting it back to IUD)
# moves its entry between these lists after passing the F5 qualification gates:
#   1. Builds for the kernel host (declares no capability in SDF_TKD_FORBIDDEN_CAPS).
#   2. Passes the CTest test host suite including per-step fault injection.
#   3. Completes a soak as an IUD with zero restarts, IOMMU faults, or IRQ timeouts.
#   4. Repeated start/stop/recover cycles leak zero resources.
#   5. Does not depend on root-filesystem files at boot.

set(SAVANXP_TKD_SDF_SOURCES
    drivers/rtl8139/rtl8139_sdf.c
)

set(SAVANXP_IUD_SDF_DRIVERS
    rtl8139
)
