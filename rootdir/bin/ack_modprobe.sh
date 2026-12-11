#!/vendor/bin/sh
D=/vendor/lib/modules
for m in \
  system_heap.ko zsmalloc.ko zram.ko \
  clk-cpu-osm-sdm660.ko cpufreq-dt.ko qcom-cpufreq-osm-sdm660.ko \
  mdt_loader.ko ubwc_config.ko qcom_boot_adsp.ko \
  drm_display_helper.ko drm_dp_aux_bus.ko drm_exec.ko drm_gpuvm.ko gpu-sched.ko \
  msm.ko panel-samsung-s6e3fa7-ams628rf01.ko \
  bam_dma.ko i2c-qup.ko i2c-algo-bit.ko i2c-gpio.ko gpio-pca953x.ko \
  s2dos03-regulator.ko zinitix.ko regulator-haptic.ko \
  sm5705_fuel_gauge.ko sm5705_charger.ko \
  qcom_pil_info.ko qcom_common.ko qcom_q6v5.ko \
  qrtr.ko qrtr-smd.ko qmi_helpers.ko qcom_sns_reg.ko \
  kfifo_buf.ko sns_smgr.ko qcom_smgr.ko \
  qcom_smgr_accel.ko qcom_smgr_gyro.ko qcom_smgr_mag.ko \
  qcom_smgr_prox.ko qcom_smgr_pressure.ko \
  sensors_class.ko a96t3x6.ko \
  qcom_q6v5_pas.ko qcom_q6v5_mss.ko ipa-legacy.ko rmnet.ko fastrpc.ko \
  qcom_pdr_msg.ko pdr_interface.ko apr.ko \
  pinctrl-lpass-lpi.ko pinctrl-sdm660-lpass-lpi.ko \
  snd-soc-qcom-common.ko snd-q6dsp-common.ko q6core.ko q6afe.ko q6afe-clocks.ko \
  q6afe-dai.ko q6adm.ko q6routing.ko q6asm.ko q6asm-dai.ko \
  q6voice-common.ko q6cvp.ko q6cvs.ko q6mvm.ko q6voice.ko q6voice-dai.ko \
  snd-soc-msm8916-analog.ko snd-soc-msm8916-digital.ko snd-soc-tfa9872.ko \
  qcom-vadc-common.ko qcom-spmi-adc5.ko snd-soc-sdm660-int.ko \
  libarc4.ko rfkill.ko cfg80211.ko mac80211.ko ath.ko ath10k_core.ko ath10k_snoc.ko \
  pwrseq-core.ko bluetooth.ko btbcm.ko btqca.ko hci_uart.ko \
  pn547.ko \
  venus-core.ko venus-dec.ko venus-enc.ko
do
    o=$(grep "^options ${m%.ko} " $D/modules.options 2>/dev/null | cut -d" " -f3-)
    /vendor/bin/insmod "$D/$m" $o 2>/dev/null
done

# zram swap: fstab swapon_all runs before these modules are loaded
if [ -e /sys/block/zram0/disksize ]; then
    echo lz4 > /sys/block/zram0/comp_algorithm
    echo 2147483648 > /sys/block/zram0/disksize
    /system/bin/mkswap /dev/block/zram0 >/dev/null 2>&1
    /system/bin/swapon -p 32758 /dev/block/zram0
    echo 100 > /proc/sys/vm/swappiness
fi
