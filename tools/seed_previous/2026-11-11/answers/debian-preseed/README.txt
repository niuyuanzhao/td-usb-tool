Debian preseed answer disk (T-Dongle)
=====================================

This disk holds preseed.cfg, the answers for an unattended Debian installation.
The Debian installer does not look for it by itself: you tell it where the file
is on its boot menu.

1. Hide the dongle's tools disk first: send `tools off` to the dongle.
   The installer reads the preseed file from the first whole disk it can
   mount. With the tools disk shown, that is the tools disk, and the
   installation stops because preseed.cfg is not there.

2. Boot the Debian installer image. In its GRUB menu, select the "Install"
   entry and press `e` to edit it.

3. Go to the line that starts with `linux` and append, after a space:

       auto=true priority=critical preseed/file=/media/preseed.cfg

   Then press Ctrl-X (or F10) to boot.

The installation then runs without questions and ERASES THE WHOLE DISK
/dev/<disk>, where `disk` is the device name you gave (for example sda for
/dev/sda). The dongle's own disks may get names like sdb too: check the
name against the machine's disk list before you present this answer disk.
