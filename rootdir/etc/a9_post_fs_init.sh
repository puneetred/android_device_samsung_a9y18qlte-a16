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

if [ -d /sys/class/devfreq/5000000.gpu ]; then
    chown system:system /sys/class/devfreq/5000000.gpu/min_freq 2>/dev/null
    chmod 0664 /sys/class/devfreq/5000000.gpu/min_freq 2>/dev/null
    echo 10 > /sys/class/devfreq/5000000.gpu/polling_interval 2>/dev/null
fi

for pol in /sys/devices/system/cpu/cpufreq/policy*; do
    if [ -d "$pol" ]; then
        chown system:system "$pol/scaling_governor" "$pol/scaling_max_freq" "$pol/scaling_min_freq" 2>/dev/null
        chmod 0664 "$pol/scaling_governor" "$pol/scaling_max_freq" "$pol/scaling_min_freq" 2>/dev/null
        echo schedutil > "$pol/scaling_governor" 2>/dev/null
        if [ -w "$pol/schedutil/rate_limit_us" ]; then
            echo 500 > "$pol/schedutil/rate_limit_us" 2>/dev/null
        fi
    fi
done

if [ -w /sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq ]; then
    echo 633600 > /sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq 2>/dev/null
fi

if [ -w /sys/devices/system/cpu/cpufreq/policy1/scaling_min_freq ]; then
    echo 300000 > /sys/devices/system/cpu/cpufreq/policy1/scaling_min_freq 2>/dev/null
fi

echo 0,5,6 > /dev/cpuset/background/cpus 2>/dev/null
echo 0,5-7 > /dev/cpuset/system-background/cpus 2>/dev/null

for rp in /sys/class/remoteproc/remoteproc*; do
    if [ -w "$rp/state" ]; then
        st="$(cat "$rp/state" 2>/dev/null)"
        if [ "$st" = "offline" ]; then
            echo start > "$rp/state" 2>/dev/null
        fi
    fi
done
