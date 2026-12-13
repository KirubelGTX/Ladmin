#!/bin/bash
# SetPower.sh - asks for governor, PL1, PL2, PL1clamp, PL2clamp and SETS them live
# "d" on any question = default = dont touch that setting at all
# Wrong input = ask again, never skip. PL3(peak) always forced to 51W, no question.
# Run with sudo: sudo ./SetPower.sh

RaplPath="/sys/class/powercap/intel-rapl:0"

# asks user for governor, loops until d/performance/powersave
AskGovernor() {
  while true; do
    read -p "Governor (d / performance / powersave): " Governor
    case "$Governor" in
      d|performance|powersave) break ;;
      *) echo "wrong input" ;;
    esac
  done
}

# asks user for PL1, loops until d or number 0-51
AskPl1() {
  while true; do
    read -p "PL1 (d or 0-51): " Pl1
    if [ "$Pl1" = "d" ]; then break; fi
    if [[ "$Pl1" =~ ^[0-9]+$ ]] && [ "$Pl1" -ge 0 ] && [ "$Pl1" -le 51 ]; then break; fi
    echo "wrong input"
  done
}

# asks user for PL2, loops until d or number 0-51
AskPl2() {
  while true; do
    read -p "PL2 (d or 0-51): " Pl2
    if [ "$Pl2" = "d" ]; then break; fi
    if [[ "$Pl2" =~ ^[0-9]+$ ]] && [ "$Pl2" -ge 0 ] && [ "$Pl2" -le 51 ]; then break; fi
    echo "wrong input"
  done
}

# asks user for PL1 clamp, loops until d/on/off
AskPl1Clamp() {
  while true; do
    read -p "PL1 clamp (d / on / off): " Pl1Clamp
    case "$Pl1Clamp" in
      d|on|off) break ;;
      *) echo "wrong input" ;;
    esac
  done
}

# asks user for PL2 clamp, loops until d/on/off
AskPl2Clamp() {
  while true; do
    read -p "PL2 clamp (d / on / off): " Pl2Clamp
    case "$Pl2Clamp" in
      d|on|off) break ;;
      *) echo "wrong input" ;;
    esac
  done
}

# applies governor to all cpus, skips if d
ApplyGovernor() {
  if [ "$Governor" = "d" ]; then return; fi
  for CpuPath in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do
    echo "$Governor" > "$CpuPath"
  done
  echo "governor set to $Governor"
}

# applies PL1 in watts to sysfs, skips if d
ApplyPl1() {
  if [ "$Pl1" = "d" ]; then return; fi
  echo "$((Pl1 * 1000000))" > "$RaplPath/constraint_0_power_limit_uw"
  echo "PL1 set to ${Pl1}W"
}

# applies PL2 in watts to sysfs, skips if d
ApplyPl2() {
  if [ "$Pl2" = "d" ]; then return; fi
  echo "$((Pl2 * 1000000))" > "$RaplPath/constraint_1_power_limit_uw"
  echo "PL2 set to ${Pl2}W"
}

# always forces PL3/peak to 51W, no question ever asked
ApplyPl3() {
  echo "$((51 * 1000000))" > "$RaplPath/constraint_2_power_limit_uw"
  echo "PL3 (peak) forced to 51W"
}

# reads current MSR 0x610 value as decimal
ReadMsr() {
  local MsrHex
  MsrHex=$(rdmsr -p 0 0x610)
  echo "$((16#$MsrHex))"
}

# applies PL1 and PL2 clamp bits to MSR 0x610, skips whichever is d
ApplyClamps() {
  if [ "$Pl1Clamp" = "d" ] && [ "$Pl2Clamp" = "d" ]; then return; fi

  local MsrDec NewMsr
  MsrDec=$(ReadMsr)
  NewMsr=$MsrDec

  if [ "$Pl1Clamp" != "d" ]; then
    if [ "$Pl1Clamp" = "on" ]; then
      NewMsr=$(( NewMsr | (1 << 16) ))
    else
      NewMsr=$(( NewMsr & ~(1 << 16) ))
    fi
    echo "PL1 clamp set to $Pl1Clamp"
  fi

  if [ "$Pl2Clamp" != "d" ]; then
    if [ "$Pl2Clamp" = "on" ]; then
      NewMsr=$(( NewMsr | (1 << 48) ))
    else
      NewMsr=$(( NewMsr & ~(1 << 48) ))
    fi
    echo "PL2 clamp set to $Pl2Clamp"
  fi

  wrmsr -p 0 0x610 "$(printf '0x%x' "$NewMsr")"
}

# main flow - ask everything first, then apply everything
AskGovernor
AskPl1
AskPl2
AskPl1Clamp
AskPl2Clamp

echo ""
echo "===== APPLYING ====="
ApplyGovernor
ApplyPl1
ApplyPl2
ApplyPl3
ApplyClamps
echo "===== DONE ====="
