# SPDX-License-Identifier: GPL-2.0
KBUILD_EXTRA_SYMBOLS += $(wildcard $(obj)/*Module.symvers) $(wildcard $(obj)/../securemsm-kernel/*Module.symvers)
LINUXINCLUDE := -I$(src)/include/peripherals_compat \
                -I$(src)/include/conn_compat/override_inc \
                -I$(src)/include/conn_compat/override_inc/uapi \
                -I$(src)/include/shared_compat/gunyah_override_inc \
                -I$(src)/include/shared_compat/gunyah_override_inc/uapi \
                $(LINUXINCLUDE)

ccflags-y += -include $(src)/include/shared_compat/k618_compat.h \
             -include $(src)/include/peripherals_compat/peripherals_extra_compat.h \
             -include $(src)/include/conn_compat/conn_mm_compat.h \
             -I$(src)/include/shared_compat/include \
             -I$(src)/include/shared_compat/include/uapi \
             -I$(src)/include/shared_compat/arch_arm64_include \
             -I$(src)/include/kalama_compat \
             -I$(src)/include/conn_compat/internal_inc \
             -I$(srctree) \
             -I$(srctree)/drivers/usb/typec/ucsi \
             -I$(srctree)/drivers/regulator \
             -I$(srctree)/drivers/rpmsg \
             -I$(srctree)/drivers/remoteproc \
             -I$(srctree)/drivers/dma \
             -I$(srctree)/drivers/thermal \
             -I$(srctree)/drivers/firmware/arm_scmi \
             -I$(srctree)/drivers/cpuidle \
             -I$(srctree)/drivers/hwtracing/stm \
             -DCONFIG_QTI_PMIC_GLINK_MODULE=1 -DCONFIG_UCSI_QTI_GLINK_MODULE=1 \
             -DCONFIG_QTI_ALTMODE_GLINK_MODULE=1 -DCONFIG_QCOM_FSA4480_I2C_MODULE=1 \
             -DCONFIG_QCOM_WCD_USBSS_I2C_MODULE=1 -DCONFIG_LEDS_QTI_FLASH_MODULE=1 \
             -DCONFIG_QCOM_VADC_COMMON_MODULE=1 -DCONFIG_QCOM_SPMI_ADC5_GEN3_MODULE=1 \
             -DCONFIG_IPA3=1 -DCONFIG_PCI_MSM=1 -DCONFIG_PCI_MSM_MSI=1 \
             -DCONFIG_MHI_BUS=1 -DCONFIG_MHI_BUS_MISC=1 -DCONFIG_INPUT_QPNP_POWER_ON=1 \
             -DCONFIG_QCOM_ESOC=1 -DCONFIG_QCOM_ESOC_DEV=1 -DCONFIG_QCOM_ESOC_CLIENT=1 \
             -DCONFIG_QCOM_ESOC_MDM_4X=1 -DCONFIG_QCOM_ESOC_MDM_DRV=1 \
             -DCONFIG_MHI_QCOM=1 -DCONFIG_EP_PCIE=1 -DCONFIG_MSM_MHI_NET_DEV=1 \
             -DCONFIG_MSM_MHI_DEV=1 -DCONFIG_QRTR_MHI=1 \
             -DCONFIG_MSM_ADSPRPC=1 -DCONFIG_HDCP_QSEECOM=1 \
             -DCONFIG_QCOM_VA_MINIDUMP=1 -DCONFIG_QCOM_MINIDUMP=1 \
             -DCONFIG_QCOM_MINIDUMP_SMEM=1 -DCONFIG_MINIDUMP_MAX_ENTRIES=200 \
             -DCONFIG_MSM_SYSSTATS=1 -DCONFIG_POWER_RESET_QCOM_DOWNLOAD_MODE=1 \
             -DCONFIG_GH_RM_DRV=1 -DCONFIG_GH_MSGQ=1 -DCONFIG_GH_DBL=1 \
             -DCONFIG_GH_IRQ_LEND=1 -DCONFIG_GH_MEM_NOTIFIER=1 -DCONFIG_GH_ARM_DRV=1 \
             -DCONFIG_QCOM_WDT_CORE=1 -DCONFIG_QCOM_WATCHDOG_BARK_TIME=11000 -DCONFIG_QCOM_WATCHDOG_PET_TIME=9360 \
             -DCONFIG_QCOM_MEM_BUF=1 -DCONFIG_QCOM_MEM_BUF_DEV=1 \
             -DCONFIG_QCOM_MEM_BUF_DEV_GH=1 -DCONFIG_QCOM_MEM_BUF_GH=1 \
             -DCONFIG_QCOM_SECURE_BUFFER=1 -DCONFIG_QTI_SCMI_VENDOR_PROTOCOL=1 \
             -DCONFIG_QCOM_SCMI_PLH=1 -DCONFIG_QCOM_SCMI_MEMLAT=1 -DCONFIG_QCOM_SCMI_PMU=1 \
             -DCONFIG_QCOM_SCMI_C1DCVS=1 -DCONFIG_QCOM_SCMI_CPUFREQ_STATS=1 \
             -DCONFIG_QCOM_DCVS=1 -DCONFIG_QCOM_MEMLAT=1 -DCONFIG_QCOM_DCVS_FP=1 \
             -DCONFIG_QCOM_CPU_VENDOR_HOOKS=1 -DCONFIG_QCOM_LLCC_PMU=1 \
             -DCONFIG_MSM_BOOT_TIME_MARKER=1 -DCONFIG_QTI_C1DCVS_SCMI_CLIENT=1 \
             -DCONFIG_GH_ARM64_DRV=1 -DCONFIG_GH_SECURE_VM_LOADER=1 \
             -DCONFIG_QCOM_MEM_BUF_MSGQ=1 -DCONFIG_QCOM_MEMORY_DUMP_V2=1 -DCONFIG_QCOM_RAMDUMP=1 \
             -DCONFIG_QCOM_RPMH=1 -DCONFIG_REGULATOR_PROXY_CONSUMER=1 \
             -DCONFIG_QCOM_SOC_SLEEP_STATS=1 -DCONFIG_MSM_QMP=1 -DCONFIG_QTI_CPU_PAUSE_COOLING_DEVICE=1 \
             -Wframe-larger-than=8192 \
             -fno-sanitize=array-bounds -fno-sanitize=local-bounds -Wno-array-bounds \
             -Wno-macro-redefined -Wno-missing-prototypes -Wno-unused-function -Wno-unused-variable \
             -Wno-unused-but-set-variable -Wno-unused-but-set-parameter -Wno-implicit-fallthrough \
             -Wno-format -Wno-enum-conversion -Wno-cast-function-type-strict \
             -Wno-incompatible-pointer-types-discards-qualifiers \
             -Wno-parentheses -Wno-sometimes-uninitialized -Wno-tautological-constant-out-of-range-compare
ccflags-y += -I$(src)/drivers/bus/mhi/controllers
ccflags-y += -I$(src)/drivers/bus/mhi/host
ccflags-y += -I$(src)/drivers/char
ccflags-y += -I$(src)/drivers/clk
ccflags-y += -I$(src)/drivers/clk/qcom
ccflags-y += -I$(src)/drivers/cpuidle/governors
ccflags-y += -I$(src)/drivers/dma-buf/heaps
ccflags-y += -I$(src)/drivers/interconnect/qcom
ccflags-y += -I$(src)/drivers/leds
ccflags-y += -I$(src)/drivers/media/platform/msm/synx
ccflags-y += -I$(src)/drivers/net/wireless/ath/ath11k
ccflags-y += -I$(src)/drivers/pinctrl
ccflags-y += -I$(src)/drivers/pinctrl/qcom
ccflags-y += -I$(src)/drivers/platform/msm/ep_pcie
ccflags-y += -I$(src)/drivers/platform/msm/mhi_dev
ccflags-y += -I$(src)/drivers/regulator
ccflags-y += -I$(src)/drivers/remoteproc
ccflags-y += -I$(src)/drivers/rpmsg
ccflags-y += -I$(src)/drivers/soc/qcom
ccflags-y += -I$(src)/drivers/soc/qcom/dcvs
ccflags-y += -I$(src)/drivers/soc/qcom/mem_buf
ccflags-y += -I$(src)/drivers/soc/qcom/memshare
ccflags-y += -I$(src)/drivers/soc/qcom/tmecom
ccflags-y += -I$(src)/drivers/staging/android
ccflags-y += -I$(src)/drivers/thermal/qcom
ccflags-y += -I$(src)/drivers/virt/gunyah

CFLAGS_drivers/leds/leds-qti-flash.o += -DOPLUS_FEATURE_CAMERA_COMMON=1 -UCONFIG_QTI_BATTERY_CHARGER

obj-m += altmode-glink.o
altmode-glink-y := drivers/soc/qcom/altmode-glink.o
obj-m += bcl_pmic5.o
bcl_pmic5-y := drivers/thermal/qcom/bcl_pmic5.o
obj-m += bcl_soc.o
bcl_soc-y := drivers/thermal/qcom/bcl_soc.o
obj-m += boot_stats.o
boot_stats-y := drivers/soc/qcom/boot_stats.o
obj-m += c1dcvs_scmi.o
c1dcvs_scmi-y := drivers/soc/qcom/dcvs/c1dcvs_scmi.o
obj-m += c1dcvs_vendor.o
c1dcvs_vendor-y := drivers/firmware/arm_scmi/c1dcvs_vendor.o
obj-m += core_hang_detect.o
core_hang_detect-y := drivers/soc/qcom/core_hang_detect.o
obj-m += cpu_hotplug.o
cpu_hotplug-y := drivers/thermal/qcom/cpu_hotplug.o
obj-m += cpu_voltage_cooling.o
cpu_voltage_cooling-y := drivers/thermal/qcom/cpu_voltage_cooling.o
obj-m += cpufreq_stats_scmi.o
cpufreq_stats_scmi-y := drivers/soc/qcom/dcvs/cpufreq_stats_scmi.o
obj-m += cpufreq_stats_vendor.o
cpufreq_stats_vendor-y := drivers/firmware/arm_scmi/cpufreq_stats_vendor.o
obj-m += dcc_v2.o
dcc_v2-y := drivers/soc/qcom/dcc_v2.o
obj-m += dcvs_fp.o
dcvs_fp-y := drivers/soc/qcom/dcvs/dcvs_fp.o
obj-m += ddr_cdev.o
ddr_cdev-y := drivers/thermal/qcom/ddr_cdev.o
obj-m += debug_symbol.o
debug_symbol-y := drivers/soc/qcom/debug_symbol.o
obj-m += dmesg_dumper.o
dmesg_dumper-y := drivers/soc/qcom/dmesg_dumper.o
obj-m += ep_pcie_drv.o
ep_pcie_drv-y := drivers/platform/msm/ep_pcie/ep_pcie.o drivers/platform/msm/ep_pcie/ep_pcie_core.o drivers/platform/msm/ep_pcie/ep_pcie_phy.o drivers/platform/msm/ep_pcie/ep_pcie_dbg.o
obj-m += frpc-adsprpc.o
frpc-adsprpc-y := drivers/char/adsprpc.o drivers/char/adsprpc_rpmsg.o drivers/char/adsprpc_compat.o
obj-m += fsa4480-i2c.o
fsa4480-i2c-y := drivers/soc/qcom/fsa4480-i2c.o
obj-m += gh_arm_drv.o
gh_arm_drv-y := drivers/virt/gunyah/gh_arm_drv.o drivers/virt/gunyah/irq.o drivers/virt/gunyah/reset.o
obj-m += gh_dbl.o
gh_dbl-y := drivers/virt/gunyah/gh_dbl.o
obj-m += gh_irq_lend.o
gh_irq_lend-y := drivers/virt/gunyah/gh_irq_lend.o
obj-m += gh_mem_notifier.o
gh_mem_notifier-y := drivers/virt/gunyah/gh_mem_notifier.o
obj-m += gh_msgq.o
gh_msgq-y := drivers/virt/gunyah/gh_msgq.o
obj-m += gh_rm_drv.o
gh_rm_drv-y := drivers/virt/gunyah/gh_rm_core.o drivers/virt/gunyah/gh_rm_iface.o
obj-m += gh_tlmm_vm_mem_access.o
gh_tlmm_vm_mem_access-y := drivers/soc/qcom/gh_tlmm_vm_mem_access.o
obj-m += gh_virt_wdt.o
gh_virt_wdt-y := drivers/virt/gunyah/gh_virt_wdt.o
obj-m += glink_pkt.o
glink_pkt-y := drivers/soc/qcom/glink_pkt.o
obj-m += hdcp_qseecom_dlkm.o
hdcp_qseecom_dlkm-y := drivers/misc/hdcp/hdcp_qseecom.o
obj-m += heap_mem_ext_v01.o
heap_mem_ext_v01-y := drivers/soc/qcom/memshare/heap_mem_ext_v01.o
obj-m += hung_task_enh.o
hung_task_enh-y := drivers/soc/qcom/hung_task_enh.o
obj-m += hvc_gunyah.o
hvc_gunyah-y := drivers/tty/hvc/hvc_gunyah.o
obj-m += ipa_fmwk.o
ipa_fmwk-y := drivers/platform/msm/ipa_fmwk/ipa_fmwk.o
obj-m += leds-qti-flash.o
leds-qti-flash-y := drivers/leds/leds-qti-flash.o
obj-m += mem-hooks.o
mem-hooks-y := drivers/soc/qcom/mem-hooks.o
obj-m += mem_buf.o
mem_buf-y := drivers/soc/qcom/mem_buf/mem-buf.o drivers/soc/qcom/mem_buf/mem-buf-gh.o
obj-m += mem_buf_dev.o
mem_buf_dev-y := drivers/soc/qcom/mem_buf/mem-buf-dev.o drivers/soc/qcom/mem_buf/mem_buf_dma_buf.o drivers/soc/qcom/mem_buf/mem-buf-ids.o drivers/soc/qcom/mem_buf/mem-buf-dev-gh.o
obj-m += mem_buf_msgq.o
mem_buf_msgq-y := drivers/soc/qcom/mem_buf/mem-buf-msgq.o
obj-m += memlat.o
memlat-y := drivers/soc/qcom/dcvs/memlat.o
obj-m += memlat_scmi.o
memlat_scmi-y := drivers/soc/qcom/dcvs/memlat_scmi.o
obj-m += memlat_vendor.o
memlat_vendor-y := drivers/firmware/arm_scmi/memlat_vendor.o
obj-m += memory_dump_v2.o
memory_dump_v2-y := drivers/soc/qcom/memory_dump_v2.o
obj-m += mhi.o
mhi-y := drivers/bus/mhi/host/init.o drivers/bus/mhi/host/main.o drivers/bus/mhi/host/pm.o drivers/bus/mhi/host/boot.o drivers/bus/mhi/host/misc.o
obj-m += mhi_cntrl_qcom.o
mhi_cntrl_qcom-y := drivers/bus/mhi/controllers/mhi_qcom.o drivers/bus/mhi/controllers/mhi_arch_qcom.o
obj-m += mhi_dev_drv.o
mhi_dev_drv-y := drivers/platform/msm/mhi_dev/mhi_mmio.o drivers/platform/msm/mhi_dev/mhi.o drivers/platform/msm/mhi_dev/mhi_ring.o drivers/platform/msm/mhi_dev/mhi_sm.o drivers/platform/msm/mhi_dev/mhi_uci.o
obj-m += mhi_dev_net.o
mhi_dev_net-y := drivers/platform/msm/mhi_dev/mhi_dev_net.o
obj-m += microdump_collector.o
microdump_collector-y := drivers/soc/qcom/microdump_collector.o
obj-m += minidump.o
minidump-y := drivers/soc/qcom/msm_minidump.o drivers/soc/qcom/minidump_smem.o
obj-m += msm_dma_iommu_mapping.o
msm_dma_iommu_mapping-y := drivers/iommu/msm_dma_iommu_mapping.o
obj-m += msm_lmh_dcvs.o
msm_lmh_dcvs-y := drivers/thermal/qcom/msm_lmh_dcvs.o
obj-m += msm_memshare.o
msm_memshare-y := drivers/soc/qcom/memshare/msm_memshare.o
obj-m += msm_sharedmem.o
msm_sharedmem-y := drivers/uio/msm_sharedmem/msm_sharedmem.o
obj-m += msm_show_epoch.o
msm_show_epoch-y := drivers/soc/qcom/msm_show_epoch.o
obj-m += msm_show_resume_irq.o
msm_show_resume_irq-y := drivers/irqchip/msm_show_resume_irq.o
obj-m += msm_sysstats.o
msm_sysstats-y := drivers/soc/qcom/msm_sysstats.o
obj-m += panel_event_notifier.o
panel_event_notifier-y := drivers/soc/qcom/panel_event_notifier.o
obj-m += pci-msm-drv.o
pci-msm-drv-y := drivers/pci/controller/pci-msm.o drivers/pci/controller/pci-msm-msi.o
obj-m += plh_scmi.o
plh_scmi-y := drivers/soc/qcom/plh_scmi.o
obj-m += plh_vendor.o
plh_vendor-y := drivers/firmware/arm_scmi/plh_vendor.o
obj-m += pmic-pon-log.o
pmic-pon-log-y := drivers/soc/qcom/pmic-pon-log.o
obj-m += pmic_glink.o
pmic_glink-y := drivers/soc/qcom/pmic_glink.o
obj-m += pmu_scmi.o
pmu_scmi-y := drivers/soc/qcom/dcvs/pmu_scmi.o
obj-m += pmu_vendor.o
pmu_vendor-y := drivers/firmware/arm_scmi/pmu_vendor.o
obj-m += policy_engine.o
policy_engine-y := drivers/thermal/qcom/policy_engine.o
obj-m += qcom-dcvs.o
qcom-dcvs-y := drivers/soc/qcom/dcvs/dcvs.o drivers/soc/qcom/dcvs/dcvs_icc.o drivers/soc/qcom/dcvs/dcvs_epss.o drivers/soc/qcom/dcvs/trace-dcvs.o
obj-m += qcom-dload-mode.o
qcom-dload-mode-y := drivers/power/reset/qcom-dload-mode.o
obj-m += qcom-pmu-lib.o
qcom-pmu-lib-y := drivers/soc/qcom/dcvs/pmu_lib.o
obj-m += qcom-scmi-mailbox.o
qcom-scmi-mailbox-y := drivers/firmware/arm_scmi/qcom-scmi-mailbox.o
obj-m += qcom-spmi-adc5-gen3.o
qcom-spmi-adc5-gen3-y := drivers/iio/adc/qcom-spmi-adc5-gen3.o
obj-m += qcom-vadc-common.o
qcom-vadc-common-y := drivers/iio/adc/qcom-vadc-common.o
obj-m += qcom_cpu_vendor_hooks.o
qcom_cpu_vendor_hooks-y := drivers/soc/qcom/qcom_cpu_vendor_hooks.o
obj-m += qcom_esoc.o
qcom_esoc-y := drivers/remoteproc/esoc_bus.o drivers/remoteproc/esoc_dev.o drivers/remoteproc/esoc_client.o drivers/remoteproc/esoc-mdm-pon.o drivers/remoteproc/esoc-mdm-4x.o drivers/remoteproc/esoc-mdm-drv.o
obj-m += qcom_iommu_util.o
qcom_iommu_util-y := drivers/iommu/qcom_iommu_util_618.o
obj-m += qcom_ipc_lite.o
qcom_ipc_lite-y := drivers/soc/qcom/qcom_ipc_lite.o
obj-m += qcom_llcc_pmu.o
qcom_llcc_pmu-y := drivers/perf/qcom_llcc_pmu.o
obj-m += qcom_logbuf_vh.o
qcom_logbuf_vh-y := drivers/soc/qcom/qcom_logbuf_vh.o
obj-m += qcom_lpm.o
qcom_lpm-y := drivers/cpuidle/governors/qcom-lpm.o drivers/cpuidle/governors/qcom-cluster-lpm.o drivers/cpuidle/governors/qcom-lpm-sysfs.o
obj-m += qcom_ramdump.o
qcom_ramdump-y := drivers/soc/qcom/qcom_ramdump.o
obj-m += qcom_rimps.o
qcom_rimps-y := drivers/soc/qcom/qcom_rimps.o
obj-m += qcom_rproc_pd.o
qcom_rproc_pd-y := drivers/soc/qcom/qcom_rproc_pd.o
obj-m += qcom_va_minidump.o
qcom_va_minidump-y := drivers/soc/qcom/qcom_va_minidump.o
obj-m += qcom_wdt_core.o
qcom_wdt_core-y := drivers/soc/qcom/qcom_wdt_core.o
obj-m += qpnp-power-on.o
qpnp-power-on-y := drivers/input/misc/qpnp-power-on.o
obj-m += qrtr-mhi.o
qrtr-mhi-y := net/qrtr/mhi.o
obj-m += qti-ocp-notifier.o
qti-ocp-notifier-y := drivers/regulator/qti-ocp-notifier.o
obj-m += qti_cpufreq_cdev.o
qti_cpufreq_cdev-y := drivers/thermal/qcom/qti_cpufreq_cdev.o
obj-m += qti_devfreq_cdev.o
qti_devfreq_cdev-y := drivers/thermal/qcom/qti_devfreq_cdev.o
obj-m += qti_qmi_cdev.o
qti_qmi_cdev-y := drivers/thermal/qcom/thermal_mitigation_device_service_v01.o drivers/thermal/qcom/qmi_cooling.o
obj-m += qti_qmi_sensor_v2.o
qti_qmi_sensor_v2-y := drivers/thermal/qcom/thermal_sensor_service_v02.o drivers/thermal/qcom/qmi_sensors_v2.o
obj-m += qti_userspace_cdev.o
qti_userspace_cdev-y := drivers/thermal/qcom/qti_userspace_cdev.o
obj-m += rq_stats.o
rq_stats-y := drivers/soc/qcom/rq_stats.o
obj-m += sdpm_clk.o
sdpm_clk-y := drivers/thermal/qcom/sdpm_clk.o
obj-m += secure_buffer.o
secure_buffer-y := drivers/soc/qcom/secure_buffer.o
obj-m += smp2p_sleepstate.o
smp2p_sleepstate-y := drivers/soc/qcom/smp2p_sleepstate.o
obj-m += soc_sleep_stats.o
soc_sleep_stats-y := drivers/soc/qcom/soc_stats.o drivers/soc/qcom/sleep_stats_common.o
obj-m += stm_p_ost.o
stm_p_ost-y := drivers/hwtracing/stm/p_ost.o
obj-m += subsystem_sleep_stats.o
subsystem_sleep_stats-y := drivers/soc/qcom/subsystem_stats.o drivers/soc/qcom/sleep_stats_common.o
obj-m += synx-driver.o
synx-driver-y := drivers/media/platform/msm/synx/synx.o drivers/media/platform/msm/synx/synx_util.o drivers/media/platform/msm/synx/synx_debugfs.o
obj-m += sys_pm_vx.o
sys_pm_vx-y := drivers/soc/qcom/sys_pm_vx.o
obj-m += sysmon_subsystem_stats.o
sysmon_subsystem_stats-y := drivers/soc/qcom/sysmon_subsystem_stats.o
obj-m += thermal_minidump.o
thermal_minidump-y := drivers/thermal/qcom/thermal_minidump.o
obj-m += thermal_pause.o
thermal_pause-y := drivers/thermal/qcom/thermal_pause.o
obj-m += ucsi_glink.o
ucsi_glink-y := drivers/usb/typec/ucsi/ucsi_glink.o
obj-m += wcd_usbss_i2c.o
wcd_usbss_i2c-y := drivers/soc/qcom/wcd-usbss-regmap.o drivers/soc/qcom/wcd-usbss-tables.o drivers/soc/qcom/wcd-usbss-utils.o drivers/soc/qcom/wcd939x-i2c.o
