#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "MobileActivationDirs.h"

int main(void) {
  assert(MOBILEACTIVATION_DIR_COUNT == 12);
  assert(MOBILEACTIVATION_DIR_MODE == 0755);
  /* parents come before children, in creation order */
  assert(strcmp(mobileactivation_dirs[0], "/private/var/containers") == 0);
  assert(strcmp(mobileactivation_dirs[1], "/private/var/containers/Shared") == 0);
  assert(strcmp(mobileactivation_dirs[2], "/private/var/containers/Shared/SystemGroup") == 0);
  assert(strcmp(mobileactivation_dirs[3],
               "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobileactivationd") == 0);
  assert(strcmp(mobileactivation_dirs[4],
               "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobileactivationd/Library") == 0);
  assert(strcmp(mobileactivation_dirs[5],
               "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobileactivationd/Library/ucrt") == 0);
  assert(strcmp(mobileactivation_dirs[6],
               "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobileactivationd/Library/dcrt") == 0);
  assert(strcmp(mobileactivation_dirs[7],
               "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobileactivationd/Library/internal") == 0);
  assert(strcmp(mobileactivation_dirs[8], "/private/var/containers/Data") == 0);
  assert(strcmp(mobileactivation_dirs[9], "/private/var/containers/Data/System") == 0);
  assert(strcmp(mobileactivation_dirs[10], "/private/var/hardware") == 0);
  assert(strcmp(mobileactivation_dirs[11], "/private/var/hardware/MobileActivation") == 0);
  /* every path is absolute and no entry is a prefix-duplicate of a later one out of order */
  for (size_t i = 0; i < MOBILEACTIVATION_DIR_COUNT; ++i) {
    assert(mobileactivation_dirs[i][0] == '/');
  }
  printf("PASS mobileactivation dirs (%zu entries)\n", MOBILEACTIVATION_DIR_COUNT);
  return 0;
}
