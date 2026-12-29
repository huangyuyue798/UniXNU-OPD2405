//
// MT6897 / OPD2405 port of MT6835Pkg MsdcImplLib.
//
// VERIFY(MT6897): this file is still the MT6835 tuning/table set. All of the
// following are MT6835 values that only a MT6897 datasheet or an OPD2405
// DTB / vendor kernel `msdc` node can confirm:
//   - gPlatformInfo: host count, pad tune register, tuning steps, quirks.
//   - clock names (TOP_MSDC50_0, TOP_MSDC30_1, IFRAO_MSDC0/1[_SRC]) must
//     exist in MT6897Pkg ClockImplLib.c (they do, because the clock tree is
//     still the MT6835 tree).
//   - eMMC / SD pin numbers in InitGpio() assume the MT6835 pinctrl layout.
//   - PMIC regulator names ("ldo_vemc", "ldo_vmch", "ldo_vmc") assume the
//     MT6358 PMIC. OPD2405 uses the MT6375 PMIC, whose regulator names and
//     voltages differ, so PowerControl() / MsdcLibConstructor() will fail
//     their RegulatorSetEnable/RegulatorSetVoltage assertions until mapped.
//
// [FDT] OPD2405 storage is UFS (UFSHCI 0x112b0000, UFS PHY 0x112a0000,
// IRQ SPI 168); the SD/eMMC path here is only relevant if the board uses a
// microSD slot on MSDC1 (none confirmed on OPD2405 yet).
//
#include <Uefi.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/DebugLib.h>
#include <Library/MsdcImplLib.h>

#include <Protocol/MtkGpio.h>
#include <Protocol/MtkClock.h>
#include <Protocol/MtkPmic.h>

MSDC_PLATFORM_INFO gPlatformInfo = {
  .NumberOfHosts = 2,      /* VERIFY(MT6897): MT6835 value, needs MT6897 datasheet/DTB confirmation */
  .UseTop = TRUE,          /* VERIFY(MT6897): MT6835 value */
  .MsdcPadTuneReg = 0xf0,  /* VERIFY(MT6897): MT6835 value */
  .TuningStep = {32, 64},  /* VERIFY(MT6897): MT6835 value */
  .AsyncFifo = TRUE,       /* VERIFY(MT6897): MT6835 value */
  .BusyCheck = TRUE,       /* VERIFY(MT6897): MT6835 value */
  .StopClkFix = TRUE,      /* VERIFY(MT6897): MT6835 value */
  .EnhanceRx = TRUE        /* VERIFY(MT6897): MT6835 value */
};

STATIC MTK_GPIO_PROTOCOL *mGpio = NULL;
STATIC MTK_CLOCK_PROTOCOL *mClock = NULL;
STATIC MTK_PMIC_PROTOCOL *mPmic = NULL;

VOID
GetSourceClockRate (
  UINT32 Index,
  UINTN *Hz)
{
  EFI_STATUS Status;
  UINT32 ClockId;

  // Get Clock Id
  // VERIFY(MT6897): MT6835 clock-tree names, needs MT6897 datasheet/DTB confirmation
  Status = mClock->GetId(Index == 0 ? "TOP_MSDC50_0" : "TOP_MSDC30_1", &ClockId);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Failed to Get Clock Id! Status = %r\n", Status));
    ASSERT_EFI_ERROR (Status);
  }

  // Get Clock Frequency
  Status = mClock->GetFrequency(ClockId, Hz);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Failed to Get Clock Frequency! Status = %r\n", Status));
    ASSERT_EFI_ERROR (Status);
  }
}

VOID
SourceClockControl (
  UINT32 Index,
  BOOLEAN Enable)
{
  EFI_STATUS Status;
  UINT32 ClockId;

  // Get Clock Id
  // VERIFY(MT6897): MT6835 clock-tree names, needs MT6897 datasheet/DTB confirmation
  Status = mClock->GetId(Index == 0 ? "IFRAO_MSDC0_SRC" : "IFRAO_MSDC1_SRC", &ClockId);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Failed to Get Clock Id! Status = %r\n", Status));
    ASSERT_EFI_ERROR (Status);
  }

  // Enable Clock
  Status = mClock->SetEnable(ClockId, Enable);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Failed to Enable Clock! Status = %r\n", Status));
    ASSERT_EFI_ERROR (Status);
  }
}

VOID
ClockControl (
  UINT32 Index,
  BOOLEAN Enable)
{
  EFI_STATUS Status;
  UINT32 ClockId;

  // Get Clock Id
  // VERIFY(MT6897): MT6835 clock-tree names, needs MT6897 datasheet/DTB confirmation
  Status = mClock->GetId(Index == 0 ? "TOP_MSDC50_0" : "TOP_MSDC30_1", &ClockId);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Failed to Get Clock Id! Status = %r\n", Status));
    ASSERT_EFI_ERROR (Status);
  }

  // Enable Clock
  Status = mClock->SetEnable(ClockId, Enable);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Failed to Enable Clock! Status = %r\n", Status));
    ASSERT_EFI_ERROR (Status);
  }

  // Get Clock Id
  Status = mClock->GetId(Index == 0 ? "IFRAO_MSDC0" : "IFRAO_MSDC1", &ClockId);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Failed to Get Clock Id! Status = %r\n", Status));
    ASSERT_EFI_ERROR (Status);
  }

  // Enable Clock
  Status = mClock->SetEnable(ClockId, Enable);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Failed to Enable Clock! Status = %r\n", Status));
    ASSERT_EFI_ERROR (Status);
  }
}

VOID
PowerControl (
  UINT32 Index,
  BOOLEAN Enable)
{
  EFI_STATUS Status;

  // VERIFY(MT6897): MT6358 regulator names ("ldo_vemc"/"ldo_vmch"/"ldo_vmc"),
  // MT6835 PMIC. OPD2405 uses the MT6375 PMIC (i2c5 @ 0x11f01000) together
  // with the shared MediaTekPkg/MT6358PmicDxe - re-map these names before
  // using MSDC on OPD2405.
  if (Index == 0 && FixedPcdGetBool(PcdStorageIsEMMC)) {
    // Enable VEMC LDO
    Status = mPmic->RegulatorSetEnable("ldo_vemc", Enable);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "Failed to Enable LDO VEMC! Status = %r\n", Status));
      ASSERT_EFI_ERROR (Status);
    }
  } else {
    // Enable VMCH LDO
    Status = mPmic->RegulatorSetEnable("ldo_vmch", Enable);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "Failed to Enable LDO VMCH! Status = %r\n", Status));
      ASSERT_EFI_ERROR (Status);
    }

    // Enable VMC LDO
    Status = mPmic->RegulatorSetEnable("ldo_vmc", Enable);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "Failed to Enable LDO VMC! Status = %r\n", Status));
      ASSERT_EFI_ERROR (Status);
    }
  }
}

VOID
InitGpio (
  UINT32 Index)
{
  // VERIFY(MT6897): MT6835 pin numbers and pinctrl modes, needs MT6897
  // datasheet/DTB confirmation. EMMC uses GPIO 55-65, SD uses GPIO 71-76.
  if (Index == 0 && FixedPcdGetBool(PcdStorageIsEMMC)) {
    // Setup EMMC GPIO
    mGpio->SetMode (58, 1); // DAT0
    mGpio->SetMode (59, 1); // DAT1
    mGpio->SetMode (60, 1); // DAT2
    mGpio->SetMode (61, 1); // DAT3
    mGpio->SetMode (62, 1); // DAT4
    mGpio->SetMode (63, 1); // DAT5
    mGpio->SetMode (64, 1); // DAT6
    mGpio->SetMode (65, 1); // DAT7
    mGpio->SetMode (56, 1); // CMD
    mGpio->SetMode (55, 1); // CLK
  }
  else {
    // Setup SDCard GPIO
    mGpio->SetMode (73, 1); // DAT0
    mGpio->SetMode (74, 1); // DAT1
    mGpio->SetMode (75, 1); // DAT2
    mGpio->SetMode (76, 1); // DAT3
    mGpio->SetMode (72, 1); // CMD
    mGpio->SetMode (71, 1); // CLK
  }
}

EFI_STATUS
EFIAPI
MsdcLibConstructor (VOID)
{
  EFI_STATUS Status;

  // Locate Gpio Protocol
  Status = gBS->LocateProtocol (&gMediaTekGpioProtocolGuid, NULL, (VOID **)&mGpio);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Failed to Locate GPIO Protocol! Status = %r\n", Status));
    ASSERT_EFI_ERROR (Status);
  }

  // Locate Clock Protocol
  Status = gBS->LocateProtocol (&gMediaTekClockProtocolGuid, NULL, (VOID **)&mClock);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Failed to Locate Clock Protocol! Status = %r\n", Status));
    ASSERT_EFI_ERROR (Status);
  }

  // Locate PMIC Protocol
  Status = gBS->LocateProtocol (&gMediaTekPmicProtocolGuid, NULL, (VOID **)&mPmic);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Failed to Locate PMIC Protocol! Status = %r\n", Status));
    ASSERT_EFI_ERROR (Status);
  }

  // Set VMCH LDO Voltage
  // VERIFY(MT6897): MT6358 regulator name + 3.3 V, needs MT6375 mapping
  Status = mPmic->RegulatorSetVoltage("ldo_vmch", 3300000);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Failed to Set VMCH LDO Voltage! Status = %r\n", Status));
    ASSERT_EFI_ERROR (Status);
  }

  // Set VMC LDO Voltage
  // VERIFY(MT6897): MT6358 regulator name + 3.3 V, needs MT6375 mapping
  Status = mPmic->RegulatorSetVoltage("ldo_vmc", 3300000);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Failed to Set VMC LDO Voltage! Status = %r\n", Status));
    ASSERT_EFI_ERROR (Status);
  }

  return Status;
}