#!/bin/bash
# check_power.sh - shows current CPU governor + PL1/PL2 power limits + clamp status
# Everything read LIVE from sysfs/MSR, nothing from saved json
# Run with sudo: sudo ./check_power.sh

echo "===== CPU GOVERNOR ====="
cat /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor | sort -u

echo ""
echo "===== POWER LIMITS ====="
PL1=$(cat /sys/class/powercap/intel-rapl:0/constraint_0_power_limit_uw)
PL2=$(cat /sys/class/powercap/intel-rapl:0/constraint_1_power_limit_uw)
PEAK=$(cat /sys/class/powercap/intel-rapl:0/constraint_2_power_limit_uw)

echo "PL1 (long_term):  $((PL1/1000000)) W"
echo "PL2 (short_term): $((PL2/1000000)) W"
echo "Peak power:       $((PEAK/1000000)) W"

echo ""
echo "===== CLAMP STATUS (live from MSR 0x610) ====="
MSR_VAL=$(rdmsr -p 0 0x610)
MSR_DEC=$((16#$MSR_VAL))
PL1_CLAMP=$(( (MSR_DEC >> 16) & 1 ))
PL2_CLAMP=$(( (MSR_DEC >> 48) & 1 ))

PL1_CLAMP_STR="off"; [ "$PL1_CLAMP" = "1" ] && PL1_CLAMP_STR="on"
PL2_CLAMP_STR="off"; [ "$PL2_CLAMP" = "1" ] && PL2_CLAMP_STR="on"

echo "PL1 clamp: $PL1_CLAMP_STR"
echo "PL2 clamp: $PL2_CLAMP_STR"
