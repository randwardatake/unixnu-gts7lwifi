#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "BootResetCore.h"
int main(void) {
  volatile uint32_t imem[1024] = {0};
  uint32_t before, after;
  imem[BR_IMEM_REASON_BYTE/4] = 0xDEADBEEF;
  assert(br_mark(imem, BR_REASON_RECOVERY, &before, &after) == 0);
  assert(before == 0xDEADBEEF && after == BR_REASON_RECOVERY);
  assert(br_read(imem, &after) == 0 && after == BR_REASON_RECOVERY);
  assert(br_known(BR_REASON_RECOVERY) && br_known(BR_REASON_BOOTLOADER) && !br_known(0x1234));
  assert(br_pon_trigger_en_no_cable(0xFF) == (uint8_t)~BR_PON_TRIGGER_MASK);
  assert(br_pon_trigger_en_no_cable(0x60) == 0x00);            /* both cable bits set -> cleared */
  assert(br_pon_trigger_en_no_cable(0x3F) == 0x1F);            /* low bits (pwrkey/RTC) untouched */
  assert(br_pon_trigger_en_no_cable(0x00) == 0x00);
  assert(BR_PON_TRIGGER_EN == 0x80 && BR_PON_TRIGGER_CBLPWR == (1u<<6) && BR_PON_TRIGGER_PON1 == (1u<<5));
  printf("PASS bootreset core (%zu checks)\n", sizeof(uint32_t));
  return 0;
}
