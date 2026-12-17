// SPDX-License-Identifier: MIT
// Ordered directory tree mobileactivationd needs before it can serve XPC: its
// group container parent and the MobileActivation hardware directory. Kept as
// a pure data table so a host test can check the order and modes without a
// kernel.
#ifndef MOBILE_ACTIVATION_DIRS_H
#define MOBILE_ACTIVATION_DIRS_H

static const char *const mobileactivation_dirs[] = {
 "/private/var/containers",
 "/private/var/containers/Shared",
 "/private/var/containers/Shared/SystemGroup",
 "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobileactivationd",
 "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobileactivationd/Library",
 "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobileactivationd/Library/ucrt",
 "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobileactivationd/Library/dcrt",
 "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobileactivationd/Library/internal",
 "/private/var/containers/Data",
 "/private/var/containers/Data/System",
 "/private/var/hardware",
 "/private/var/hardware/MobileActivation",
};

#define MOBILEACTIVATION_DIR_COUNT \
 (sizeof(mobileactivation_dirs) / sizeof(mobileactivation_dirs[0]))

#define MOBILEACTIVATION_DIR_MODE 0755

#endif
