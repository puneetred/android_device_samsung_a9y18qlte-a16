#!/vendor/bin/sh
for n in activate duration brightness state; do
    if [ -e "/sys/class/leds/vibrator/$n" ]; then
        chown system:system "/sys/class/leds/vibrator/$n" 2>/dev/null
        chmod 0664 "/sys/class/leds/vibrator/$n" 2>/dev/null
    fi
done

for r in /sys/class/rfkill/rfkill*; do
    if [ -r "$r/type" ] && [ "$(cat "$r/type" 2>/dev/null)" = "bluetooth" ]; then
        chown bluetooth:bluetooth "$r/state" 2>/dev/null
        chmod 0660 "$r/state" 2>/dev/null
    fi
done

if [ -e /dev/dma_heap/system ]; then
    chown system:graphics /dev/dma_heap/system 2>/dev/null
    chmod 0666 /dev/dma_heap/system 2>/dev/null
fi

for gdf in /sys/class/devfreq/*.gpu /sys/class/devfreq/*kgsl* /sys/class/kgsl/kgsl-3d0/devfreq; do
    if [ -d "$gdf" ]; then
        chown system:system "$gdf/min_freq" 2>/dev/null
        chmod 0664 "$gdf/min_freq" 2>/dev/null
        echo 10 > "$gdf/polling_interval" 2>/dev/null
    fi
done

if [ -d /sys/class/devfreq/1da4000.ufshc ]; then
    chown system:system /sys/class/devfreq/1da4000.ufshc/min_freq 2>/dev/null
    chmod 0664 /sys/class/devfreq/1da4000.ufshc/min_freq 2>/dev/null
fi

if [ -w /sys/devices/system/cpu/cpufreq/schedutil/rate_limit_us ]; then
    echo 100 > /sys/devices/system/cpu/cpufreq/schedutil/rate_limit_us 2>/dev/null
fi

for pol in /sys/devices/system/cpu/cpufreq/policy*; do
    if [ -d "$pol" ]; then
        chown system:system "$pol/scaling_governor" "$pol/scaling_max_freq" "$pol/scaling_min_freq" 2>/dev/null
        chmod 0664 "$pol/scaling_governor" "$pol/scaling_max_freq" "$pol/scaling_min_freq" 2>/dev/null
        if [ "$(getprop vendor.post_boot.parsed 2>/dev/null)" != "1" ]; then
            echo schedutil > "$pol/scaling_governor" 2>/dev/null
        fi
        if [ -w "$pol/schedutil/rate_limit_us" ]; then
            echo 100 > "$pol/schedutil/rate_limit_us" 2>/dev/null
        fi
    fi
done

if [ "$(getprop vendor.post_boot.parsed 2>/dev/null)" != "1" ]; then
    if [ -w /sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq ]; then
        echo 633600 > /sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq 2>/dev/null
    fi

    if [ -w /sys/devices/system/cpu/cpufreq/policy1/scaling_min_freq ]; then
        echo 300000 > /sys/devices/system/cpu/cpufreq/policy1/scaling_min_freq 2>/dev/null
    fi
fi

echo 0,5,6 > /dev/cpuset/background/cpus 2>/dev/null
echo 0,5-7 > /dev/cpuset/system-background/cpus 2>/dev/null

# Runtime scheduler, VM/ZRAM, UFS queue, and LITTLE-core IRQ balancing
echo 0 > /proc/sys/kernel/sched_schedstats 2>/dev/null
echo 2 > /proc/sys/kernel/sched_pelt_multiplier 2>/dev/null
echo 0 > /proc/sys/vm/page-cluster 2>/dev/null
echo 80 > /proc/sys/vm/vfs_cache_pressure 2>/dev/null
echo 50 > /proc/sys/vm/watermark_scale_factor 2>/dev/null
echo 15 > /proc/sys/vm/dirty_background_ratio 2>/dev/null
echo 30 > /proc/sys/vm/dirty_ratio 2>/dev/null
echo 1500 > /proc/sys/vm/dirty_writeback_centisecs 2>/dev/null

for b in /sys/block/sd[a-d]/queue; do
    if [ -d "$b" ]; then
        echo none > "$b/scheduler" 2>/dev/null
        echo 256 > "$b/read_ahead_kb" 2>/dev/null
        echo 2 > "$b/rq_affinity" 2>/dev/null
        echo 128 > "$b/nr_requests" 2>/dev/null
        echo 0 > "$b/add_random" 2>/dev/null
        echo 0 > "$b/iostats" 2>/dev/null
    fi
done

if [ -d /sys/block/zram0/queue ]; then
    echo 0 > /sys/block/zram0/queue/read_ahead_kb 2>/dev/null
    echo 0 > /sys/block/zram0/queue/add_random 2>/dev/null
    echo 0 > /sys/block/zram0/queue/iostats 2>/dev/null
fi

# Spread top device IRQs across LITTLE cores (0=01, 5=20, 6=40, 7=80)
set_irq_aff() {
    pat="$1"
    mask="$2"
    for line_irq in $(grep "$pat" /proc/interrupts 2>/dev/null | cut -d: -f1 | tr -d ' '); do
        [ -n "$line_irq" ] && echo "$mask" > "/proc/irq/$line_irq/smp_affinity" 2>/dev/null
    done
}
set_irq_aff "ufshcd" "20"
set_irq_aff "gpu-irq" "40"
set_irq_aff "kgsl" "40"
set_irq_aff "glink-smem" "80"
set_irq_aff "glink-rpm" "20"
set_irq_aff "smp2p-mpss" "40"
set_irq_aff "i2c_qup" "01"
set_irq_aff "WLAN_CE_0" "01"
set_irq_aff "WLAN_CE_1" "20"
set_irq_aff "WLAN_CE_2" "40"
set_irq_aff "WLAN_CE_3" "80"
set_irq_aff "WLAN_CE_4" "01"
set_irq_aff "WLAN_CE_5" "20"
set_irq_aff "WLAN_CE_7" "40"
set_irq_aff "WLAN_CE_8" "80"
set_irq_aff "WLAN_CE_9" "01"
set_irq_aff "WLAN_CE_10" "20"
set_irq_aff "WLAN_CE_11" "40"

for rp in /sys/class/remoteproc/remoteproc*; do
    if [ -w "$rp/state" ]; then
        st="$(cat "$rp/state" 2>/dev/null)"
        if [ "$st" = "offline" ]; then
            echo start > "$rp/state" 2>/dev/null
        fi
    fi
done

# Allow heavy 1440p Vulkan/compute frames (e.g. 3DMark Wild Life on Adreno 512) up to 10s before long-IB timeout
if [ -w /sys/class/kgsl/kgsl-3d0/dispatch/drawobj_timeout ]; then
    echo 10000 > /sys/class/kgsl/kgsl-3d0/dispatch/drawobj_timeout 2>/dev/null
fi
