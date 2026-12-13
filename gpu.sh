# Lock GPU to always run at max (1350 MHz), no ramp-up delay
echo 1350 | sudo tee /sys/class/drm/card1/gt_min_freq_mhz

# Verify it took effect
cat /sys/class/drm/card1/gt_min_freq_mhz
cat /sys/class/drm/card1/gt_cur_freq_mhz
