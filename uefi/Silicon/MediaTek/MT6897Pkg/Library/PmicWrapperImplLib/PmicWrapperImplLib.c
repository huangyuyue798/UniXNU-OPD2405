#include <Library/PmicWrapperImplLib.h>

//
// VERIFY(MT6897): MT6835 value, needs MT6897 datasheet/DTB confirmation.
//
// This register map is the MT6835 PMIC wrapper (WACS2 / SWINF2 layout, slave
// id 4) copied verbatim from uefi-tb365fc MT6835Pkg. OPD2405 uses the MT6375
// PMIC (i2c5 @ 0x11f01000) behind the MT6897 PMIC interface, whose command /
// data register offsets and slave id differ from MT6835. PmicWrapperDxe
// resolves the wrapper base from the platform memory-map region named
// "PMIC Wrapper" (opd2405's MemoryMapLib maps it at 0x1CC04000, size 0x1000,
// described there as the MT6897 SPMI block); the base is NOT in this file.
// The WACS2/SWINF2 offsets below are the MT6835 pwrap layout and are very
// unlikely to apply to an SPMI wrapper. Confirm every offset below against
// the MT6897 pwrap/SPMI driver / OPD2405 DTB before enabling regulators.
//
MTK_PMIC_WRAPPER_PLATFORM_INFO gPlatformInfo = {
  .RegMap = {
    [PmicWrapperInitDone2]     = 0x0,    /* VERIFY(MT6897): MT6835 value */
    [PmicWrapperWacs2Cmd]      = 0x880,  /* VERIFY(MT6897): MT6835 value */
    [PmicWrapperWacs2VldClr]   = 0x8A4,  /* VERIFY(MT6897): MT6835 value */
    [PmicWrapperWacs2RData]    = 0x8A8,  /* VERIFY(MT6897): MT6835 value */
    [PmicWrapperSwinf2WData31] = 0x884,  /* VERIFY(MT6897): MT6835 value */
    [PmicWrapperSwinf2RData31] = 0x894,  /* VERIFY(MT6897): MT6835 value */
  },
  .ArbCapabilities = TRUE,  /* VERIFY(MT6897): MT6835 value */
  .SlaveId = 4,             /* VERIFY(MT6897): MT6835 value; OPD2405 PMIC is MT6375 (check its PMIF slave id) */
};
