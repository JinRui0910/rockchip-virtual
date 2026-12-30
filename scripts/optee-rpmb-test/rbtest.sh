#!/bin/sh
export PATH=/usr/bin:/usr/sbin:/bin:/sbin
mount -t proc proc /proc 2>/dev/null
mount -t sysfs sysfs /sys 2>/dev/null
mount -t devtmpfs dev /dev 2>/dev/null
mount -t tmpfs tmpfs /tmp 2>/dev/null
echo "T0" > /dev/console
/usr/bin/tee-supplicant > /dev/null 2>&1 &
echo "T1 after-supp-fork" > /dev/console
read U < /proc/uptime; echo "T2 uptime $U" > /dev/console
while read L; do :; done < /etc/hostname
echo "T3 disk-read-ok" > /dev/console
/bin/sleep 2
echo "T4 after-sleep" > /dev/console
/usr/bin/rbtest > /tmp/rbtest.log 2>&1 &
echo "T5 rbtest forked" > /dev/console
/bin/sleep 10
echo "T6 after-wait" > /dev/console
cat /tmp/rbtest.log > /dev/console 2>&1
echo "T7 done" > /dev/console
sleep 3600
