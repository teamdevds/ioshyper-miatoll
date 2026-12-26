#!/bin/sh
# on the phone: lock, run on battery (USB input suspended 200 s), settle 30 s, then 12 x 10 s samples of battery mA
H=/private/var/hakios
$H/key >/dev/null 2>&1; sleep 3
$H/sc kern.hakios.usb_suspend 200 >/dev/null
sleep 30
echo "backlight $(sysctl -n hw.backlight.power) charger $(sysctl -n kern.hakios.battery_charger_present)"
i=0; sum=0; while [ $i -lt 12 ]; do sleep 10; c=$(sysctl -n kern.hakios.battery_current_ma); sum=$((sum + c)); printf "%s " $c; i=$((i+1)); done
echo; echo "mean_mA $((sum / 12))"
sysctl -n kern.bootargs | tr ' ' '\n' | grep "deep_idle"
