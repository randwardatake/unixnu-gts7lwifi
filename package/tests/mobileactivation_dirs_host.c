#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "MobileActivationDirs.h"

static void assert_parent_before_child(const char *parent, const char *child) {
  size_t lp = strlen(parent);
  assert(strncmp(child, parent, lp) == 0);
  assert(child[lp] == '/');
}

int main(void) {
  assert(MOBILEACTIVATION_DIR_COUNT == 17);
  assert(MOBILEACTIVATION_DIR_MODE == 0755);
  /* name-based MCM group container */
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
  /* MCM UUID container for systemgroup.com.apple.mobileactivationd */
  assert(strcmp(mobileactivation_dirs[8],
               "/private/var/containers/Shared/SystemGroup/83B39DBF-09DC-4D26-BADB-D4D81C169317") == 0);
  assert(strcmp(mobileactivation_dirs[9],
               "/private/var/containers/Shared/SystemGroup/83B39DBF-09DC-4D26-BADB-D4D81C169317/Library") == 0);
  assert(strcmp(mobileactivation_dirs[10],
               "/private/var/containers/Shared/SystemGroup/83B39DBF-09DC-4D26-BADB-D4D81C169317/Library/ucrt") == 0);
  assert(strcmp(mobileactivation_dirs[11],
               "/private/var/containers/Shared/SystemGroup/83B39DBF-09DC-4D26-BADB-D4D81C169317/Library/dcrt") == 0);
  assert(strcmp(mobileactivation_dirs[12],
               "/private/var/containers/Shared/SystemGroup/83B39DBF-09DC-4D26-BADB-D4D81C169317/Library/internal") == 0);
  assert(strcmp(mobileactivation_dirs[13], "/private/var/containers/Data") == 0);
  assert(strcmp(mobileactivation_dirs[14], "/private/var/containers/Data/System") == 0);
  assert(strcmp(mobileactivation_dirs[15], "/private/var/hardware") == 0);
  assert(strcmp(mobileactivation_dirs[16], "/private/var/hardware/MobileActivation") == 0);
  /* every path is absolute and parents come before children */
  for (size_t i = 0; i < MOBILEACTIVATION_DIR_COUNT; ++i) {
    assert(mobileactivation_dirs[i][0] == '/');
    for (size_t j = 0; j < i; ++j) {
      size_t lj = strlen(mobileactivation_dirs[j]);
      if (strncmp(mobileactivation_dirs[i], mobileactivation_dirs[j], lj) == 0 &&
          mobileactivation_dirs[i][lj] == '/')
        assert_parent_before_child(mobileactivation_dirs[j], mobileactivation_dirs[i]);
    }
  }
  assert_parent_before_child(mobileactivation_dirs[2], mobileactivation_dirs[8]);
  assert_parent_before_child(mobileactivation_dirs[8], mobileactivation_dirs[9]);
  assert_parent_before_child(mobileactivation_dirs[9], mobileactivation_dirs[10]);
  assert_parent_before_child(mobileactivation_dirs[9], mobileactivation_dirs[11]);
  assert_parent_before_child(mobileactivation_dirs[9], mobileactivation_dirs[12]);
  printf("PASS mobileactivation dirs (%zu entries)\n", MOBILEACTIVATION_DIR_COUNT);
  return 0;
}
