// SPDX-License-Identifier: BSD-2-Clause-Patent
// ShengSd.h - SM8250 SDCC2 microSD probe driver declarations (probe-only v1).
#ifndef SHENG_SD_H
#define SHENG_SD_H

#include <IOKit/IOService.h>

class ShengSd : public IOService {
  OSDeclareDefaultStructors (ShengSd)
public:
  IOService *probe (IOService *provider, SInt32 *score) override;
  bool start (IOService *provider) override;
  void stop (IOService *provider) override;
  bool terminate (IOOptionBits options) override;
  void free () override;
};

#endif
