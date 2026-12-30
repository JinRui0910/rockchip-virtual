#!/bin/sh
# Rehearsal init (/init=/rbtest.sh) for the OP-TEE-over-RPMB test image.
# Assumes the test rootfs copy has:
#   /usr/bin/tee-supplicant (optee_client 4.9.0 built with RPMB_EMU=0),
#   /usr/bin/rbtest (libteec client), /usr/lib/optee_armtz/*.ta.
export PATH=/usr/bin:/usr/sbin:/bin:/sbin
mount -t proc proc /proc 2>/dev/null
mount -t sysfs sysfs /sys 2>/dev/null
mount -t devtmpfs dev /dev 2>/dev/null
mount -t tmpfs tmpfs /tmp 2>/dev/null
echo "M0" > /dev/console
# Warm-up read of the TA file: without a prior read from the guest the
# tee-supplicant LOAD_TA sometimes served the TA with the RW segment zeroed
# (see README).  Keep this read before starting the supplicant.
md5sum /lib/optee_armtz/023f8f1a-292a-432b-8fc4-de8471358067.ta > /dev/console 2>&1
dd if=/lib/optee_armtz/023f8f1a-292a-432b-8fc4-de8471358067.ta bs=1 skip=$((0x15000)) count=16 2>/dev/null | od -An -tx1 >> /dev/console 2>&1
echo "M1" > /dev/console
/usr/bin/tee-supplicant -f /tmp 2>&1 &
/bin/sleep 1
/usr/bin/rbtest 2>&1 &
/bin/sleep 15
echo "M3 done" > /dev/console
sleep 3600
