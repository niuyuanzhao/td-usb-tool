$WinpeDriver$ - drivers for Windows Setup (T-Dongle answer disk)
================================================================

Windows Setup looks for a folder named $WinpeDriver$ at the root of every
attached drive and loads the drivers it finds there (each driver as its .inf
file with the files it names), both for Setup itself (for example a storage
controller Setup cannot see a disk without) and for the installed system.

This sample holds no drivers. To add some, put each driver in its own folder
inside the answer set's `drivers` directory on the TF card, for example:

    /tdongle/answers/windows-autounattend/drivers/storage/iaStorVD.inf
    /tdongle/answers/windows-autounattend/drivers/storage/iaStorVD.sys
    /tdongle/answers/windows-autounattend/drivers/storage/iaStorVD.cat

The dongle copies that directory to $WinpeDriver$ on the answer disk.
Card file and folder names may use only A-Z a-z 0-9 _ . - (no spaces).
