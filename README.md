# Android 16 Device Configuration for Samsung Galaxy A9 (2018) (`SM-A920F` / `a9y18qlte`)

Device tree, mainline Linux 6.12 runtime vendor configs, custom HALs, and boot packaging tools for running **Android 16 GSI** (`CP11.251209.009.A1`) on `SM-A920F` (`sdm660` / Adreno 512).

## Repository Contents
- `BoardConfig.mk`, `device.mk`, `lineage_a9y18qlte.mk`: Device & partition definitions.
- `hwc2_msm/`: Custom DRM/KMS Hardware Composer 2 (`hwcomposer.qcom.so`) built for mainline `msm_drm` + `minigbm`.
- `hal/`: Standalone AIDL/HIDL HAL services and shims (`power`, `audio`, `bluetooth`, `vibrator`, `diag_router`).
- `shims/`: Vendor compatibility shims (`rmt_uio_shim`, `hidltransport_shim`, `wifi_keystore_stub`, `health_shim`, `gralloc_shim`).
- `rootdir/`: Runtime init `.rc` / `.sh` scripts (`a9_hw_perms.rc`, `a9_post_fs_init.sh`, `init.mainline.usb.rc`, `init.qcom.rc`, `init.target.rc`, `ueventd.rc`) and ramdisk `fstab.{qcom,default}`.
- `vendor.prop`, `configs/vintf/`, `sepolicy/`: Runtime properties, VINTF manifest, compatibility matrix, and prebuilt vendor SELinux CIL/file_contexts.
- `tools/`: `mkbootimg.py` and `build_boot.py` for generating 64 MiB Samsung ABL boot images.

## Companion Repositories
- Kernel (`Linux 6.12.96`): `android_kernel_samsung_a9y18qlte`
- Gralloc (`minigbm`): `android_external_minigbm_a9y18qlte`
- Proprietary Vendor & Mainline Prebuilts: `proprietary_vendor_samsung_a9y18qlte`
