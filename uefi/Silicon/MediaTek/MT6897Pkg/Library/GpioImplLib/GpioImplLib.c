#include <Library/GpioImplLib.h>

//
// VERIFY(MT6897): MT6835 value, needs MT6897 datasheet/DTB confirmation.
//
// Every field below (register offsets, data-out/data-in/mode spacing and
// MaxPin = 189) was copied verbatim from uefi-tb365fc MT6835Pkg. MT6897 is a
// newer pin-controller revision; its pin count and upper-bank register
// layout are not expected to match MT6835, so treat all of it as
// unconfirmed. GpioDxe resolves the controller base from the platform
// memory-map region named "Pinctrl"; the base is NOT in this file.
// The pin numbers used by MsdcImplLib (55-65, 71-76) assume this table.
// Do not trust any pin index until this table is re-derived from the MT6897
// datasheet / OPD2405 DTB pinctrl node.
//
MTK_GPIO_PLATFORM_INFO gPlatformInfo = {
  .SetOffset     = 0x4,    /* VERIFY(MT6897): MT6835 value */
  .ResetOffset   = 0x8,    /* VERIFY(MT6897): MT6835 value */
  .DirOffset     = 0x0,    /* VERIFY(MT6897): MT6835 value */
  .DataOutOffset = 0x100,  /* VERIFY(MT6897): MT6835 value */
  .DataInOffset  = 0x200,  /* VERIFY(MT6897): MT6835 value */
  .ModeOffset    = 0x300,  /* VERIFY(MT6897): MT6835 value */
  .MaxPin        = 189,    /* VERIFY(MT6897): MT6835 value, MT6897 pin count unconfirmed */
};
