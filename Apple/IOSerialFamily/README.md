`IOSerialDriverSync.h` and `IOSerialStreamSync.h` are Apple's, from [IOSerialFamily](https://github.com/apple-oss-distributions/IOSerialFamily), tag `IOSerialFamily-93.200.2`, folder `IOSerialFamily.kmodproj`, unchanged.
They are under the Apple Public Source License, version 1.1, in `APPLE_LICENSE`, also from there; the rest of this repository is not. RP1Header includes them, as the SDK has no headers for this family.

This is the newest source that Apple has published of the family; macOS 26.5 has version 118. `Tools/Header/check-kext.py` compares the size of the driver's class and the order of its methods with macOS 26.5's binary at each build.
