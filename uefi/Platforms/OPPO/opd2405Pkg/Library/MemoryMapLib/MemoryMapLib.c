/**
  OPPO Pad 3 (OPD2405, MediaTek MT6897 / Dimensity 8350) memory map.

  Ported from the previous-generation MediaTek reference platform memory map. Every descriptor is
  tagged with its provenance:

    [OPD2405]  measured / taken from the OPD2405 boot FDT
               (shuilimeiyu/opd2405-mainline, mt6897.dtsi + panel driver):
                 12 GiB DRAM at 0x40000000, span 0x300000000
                   (MemTotal 11944588 kB, end 0x340000000)
                 framebuffer 0xF93AF000 size 0x6C50000 (visible 2800x2000,
                   scan 2816 px, stride 11264 B, 32 bpp)
                 GICD 0x0C400000, GICR 0x0C440000
                 UART0 0x11001000, UFS 0x112B0000 (0x3000) + PHY 0x112A0000
                 GPU 0x13000000, GPUEB 0x13C00000, disp_pwm0 0x1100E000
                 WDT 0x1C00A000, keypad 0x1C00E000
    [SAME-SOC] taken from the 12 GiB MT6897 reference (TB375FC vendor DTB
               reserved-memory) because the template platform ends at 8 GiB
               (0x240000000). Used for the
               high-DRAM top blocks 0x33B400000..0x340000000 only.
               VERIFY(OPD2405): reconcile with OPD2405 /proc/iomem.
    [TEMPLATE] inherited from the template platform's mblock layout. The OPD2405
               /proc/iomem and LK mblock dump have NOT been captured yet, so
               these carveouts are kept as-is (the safe direction: reserving
               an address that is actually free only loses RAM; treating a
               real carveout as Conv can take the CPU down). Every one of
               them is VERIFY(OPD2405).

  LK mblock/reservation layout inherited from the template platform (8 GiB device):

    0x40000000  mb_kernel, 0x07C80000 (LK decompresses BootShim + FD here)
    0x47C80000  mb_dtb, 0x00400000 (LK copies the appended DTB here, x0)
    0x48080000  aee_debug_kinfo, then pstore, minirdump
    0x48200000  BL31
    0x48500000  pl-drambuf, pl-boottag
    0x50700000  aee_lk
    0x50F00000  BL33 (LK itself)
    0x62F00000  system_bl2-ext
    0x66F00000  mb_ramdisk, 0x04000000 (boot image ramdisk_addr)
    0x7FFBF000  log_store
    0xBFE00000  atf-log
    0xF93AF000  framebuffer, 0x06C50000 [OPD2405] (LK disp_init, 2800x2000x32)

  UEFI occupies the start of the kernel mblock:
    0x40000000  FD_BASE (Resources/Configs/opd2405.toml), 4 MiB
    0x40400000  Boot payload window, 16 MiB
    0x41400000  UEFI stack, 0x40000
    0x41440000  DXE heap up to 0x47C00000

  LK gets kernel_addr 0x40000000 from the stock vendor_boot header and
  decompresses the boot image kernel (the UEFI FD) there. Android 13+ with an
  init_boot partition ignores the ramdisk of the boot image, so the UniXNU
  payload is appended to the FD inside the same gzip stream; LK writes it to
  0x40400000, where BootRamdiskDxe expects it.
  VERIFY(OPD2405): kernel_addr, ramdisk_addr and tags_addr above are the
  template platform's vendor_boot v4 values; the OPD2405 header has not been measured.

  Known SAME-SOC differences that are NOT yet applied here (still [TEMPLATE],
  reconcile against OPD2405 /proc/iomem before trusting the map):
    - TB375FC vendor DTB places BL31 at 0x48800000 (2 MiB), not 0x48200000;
      TEE reserved is 0x70000000 + 0x5000000 (not 0x4600000);
      GPUEB/SSPM/VCP/ATF-log/display-debug blocks sit at different offsets
      (e.g. GPUEB shared 0x7FE70000, SSPM AP shared 0x9F06F000,
      VCP 0xBF600000, ATF log 0xBFE00000 + 0x200000).
    - 0x100000000..0x140000000 is kept reserved: on the template platform LK did not list
      it as free. On a 12 GiB MT6897 it may be ordinary RAM; verify.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryMapLib.h>

#define OPD2405_FD_BASE            0x40000000ULL
#define OPD2405_FD_AREA_END        0x47C00000ULL
#define OPD2405_PAYLOAD_SIZE       0x03000000ULL
#define OPD2405_STACK_SIZE         0x00040000ULL

//
// [OPD2405] DRAM span and LK scanout carveout (documentation / future use).
//
#define OPD2405_DRAM_BASE          0x40000000ULL
#define OPD2405_DRAM_END           0x340000000ULL
#define OPD2405_FB_BASE            0xF93AF000ULL
#define OPD2405_FB_SIZE            0x06C50000ULL

STATIC
EFI_MEMORY_REGION_DESCRIPTOR
gMemoryDescriptor[] = {
  // Name, Address, Length, HobOption, ResourceType, ResourceAttribute, MemoryType, ArmAttribute

  // DDR Regions
  {"UEFI FD",            0x40000000, 0x00400000, AddMem, SYS_MEM, SYS_MEM_CAP, BsCode, WRITE_BACK},    // Fixed up from FD_BASE/FD_SIZE; VERIFY(OPD2405) base/size
  {"Boot Payload",       0x40400000, 0x03000000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // Fixed up from FD_BASE/FD_SIZE; VERIFY(OPD2405)
  {"UEFI Stack",         0x41400000, 0x00040000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK},    // Fixed up from FD_BASE/FD_SIZE; VERIFY(OPD2405)
  {"DXE Heap",           0x41440000, 0x067C0000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK},    // Fixed up from FD_BASE/FD_SIZE; VERIFY(OPD2405)
  {"DDR Before DTB",     0x47C00000, 0x00080000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN}, // VERIFY(OPD2405) [TEMPLATE]
  {"LK DTB",             0x47C80000, 0x00400000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405) tags_addr [TEMPLATE]
  {"AEE Debug KInfo",    0x48080000, 0x00010000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405) [TEMPLATE]
  {"PStore",             0x48090000, 0x000E0000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405) [TEMPLATE]
  {"MiniRdDump",         0x48170000, 0x00010000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405) [TEMPLATE]
  {"DDR Mid 0",          0x48180000, 0x00080000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN}, // VERIFY(OPD2405) [TEMPLATE]
  {"BL31",               0x48200000, 0x00200000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405): TB375FC vendor DTB has BL31 at 0x48800000 [TEMPLATE]
  {"DDR Mid 1a",         0x48400000, 0x00001000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN}, // VERIFY(OPD2405) [TEMPLATE]
  {"Crypto HW",          0x48401000, 0x00001000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405) [TEMPLATE]
  {"DDR Mid 1b",         0x48402000, 0x000FE000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN}, // VERIFY(OPD2405) [TEMPLATE]
  {"PL DRAMBuf",         0x48500000, 0x00100000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405) [TEMPLATE]
  {"PL BootTag",         0x48600000, 0x00100000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405) [TEMPLATE]
  {"DDR Mid 2",          0x48700000, 0x08000000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN}, // VERIFY(OPD2405) [TEMPLATE]
  {"AEE LK",             0x50700000, 0x00800000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405) [TEMPLATE]
  {"BL33",               0x50F00000, 0x12000000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405) [TEMPLATE]
  {"System BL2 Ext",     0x62F00000, 0x02000000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405) [TEMPLATE]
  {"DDR Mid 3",          0x64F00000, 0x02000000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN}, // VERIFY(OPD2405) [TEMPLATE]
  {"Boot Ramdisk",       0x66F00000, 0x04000000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405) ramdisk_addr [TEMPLATE]
  // Carveouts inside the conventional DDR runs, taken from the template
  // platform's live device tree /reserved-memory. The secure windows are invisible to a
  // non-secure accessor: a boot payload window placed over them takes the CPU
  // down on the first access, so they must never be Conv here.
  // VERIFY(OPD2405): none of these low-DRAM carveouts has been confirmed on
  // OPD2405 yet; see the header for the known TB375FC differences.
  {"DDR High 0a",        0x6AF00000, 0x05100000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN}, // VERIFY(OPD2405) [TEMPLATE]
  {"TEE Reserved",       0x70000000, 0x04600000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405): TB375FC has 0x5000000 here [TEMPLATE]
  {"DDR High 0b",        0x74600000, 0x08A00000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN}, // VERIFY(OPD2405) [TEMPLATE]
  {"CONSYS EMI",         0x7D000000, 0x00800000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405): TB375FC consys EMI 0x8CC00000+0xD00000 [TEMPLATE]
  {"WiFi EMI",           0x7D800000, 0x00600000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405): TB375FC wifi EMI 0x8D900000+0x1400000 [TEMPLATE]
  {"DDR High 0c",        0x7DE00000, 0x00680000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN}, // VERIFY(OPD2405) [TEMPLATE]
  {"GPUEB Shared",       0x7E480000, 0x00180000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405): TB375FC GPUEB shared 0x7FE70000 [TEMPLATE]
  {"TEE Secmem",         0x7E600000, 0x00600000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405): TB375FC tee_secmem 0x7F400000+0x900000 [TEMPLATE]
  {"MTK SMMU Pgd",       0x7EC00000, 0x01200000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405): TB375FC protpgd 0xF9E00000 [TEMPLATE]
  {"DDR High 0d",        0x7FE00000, 0x000B0000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN}, // VERIFY(OPD2405) [TEMPLATE]
  {"MCUPM Reserved",     0x7FEB0000, 0x00100000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405): TB375FC MCUPM 0x7FD00000 [TEMPLATE]
  {"DDR High 0e",        0x7FFB0000, 0x0000F000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN}, // VERIFY(OPD2405) [TEMPLATE]
  {"Log Store",          0x7FFBF000, 0x00040000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405) [TEMPLATE]
  {"EMI MBIST",          0x7FFFF000, 0x00001000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405) [TEMPLATE]
  {"DDR High 1a",        0x80000000, 0x0F000000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN}, // VERIFY(OPD2405) [TEMPLATE]
  {"SCP Share",          0x8F000000, 0x00AA0000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405) [TEMPLATE]
  {"DDR High 1b",        0x8FAA0000, 0x0FEC0000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN}, // VERIFY(OPD2405) [TEMPLATE]
  {"SSPM AP Shared",     0x9F960000, 0x00110000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405): TB375FC SSPM AP shared 0x9F06F000 [TEMPLATE]
  {"Debug MET",          0x9FA70000, 0x00400000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405): TB375FC debug MET 0x9F17F000+0xC00000 [TEMPLATE]
  {"SSPM Reserved",      0x9FE70000, 0x00180000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405): TB375FC SSPM reserved 0x9FD7F000 [TEMPLATE]
  {"DDR High 1c",        0x9FFF0000, 0x1EB10000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN}, // VERIFY(OPD2405) [TEMPLATE]
  {"VCP Reserved",       0xBEB00000, 0x00800000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405): TB375FC vcp 0xBF600000 [TEMPLATE]
  {"SCP Reserved",       0xBF300000, 0x00900000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405) [TEMPLATE]
  {"GZ Log",             0xBFC00000, 0x00041000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405) [TEMPLATE]
  {"DDR High 1d",        0xBFC41000, 0x001BF000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN}, // VERIFY(OPD2405) [TEMPLATE]
  {"ATF Log",            0xBFE00000, 0x00200000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // VERIFY(OPD2405) [TEMPLATE]
  // 0xC0000000..0xF93AF000: trimmed from the template's 0xFC000000 so it
  // ends at the OPD2405 framebuffer carveout. The template's DfdMCU Dump
  // (0xFC000000) and DDR High 2b entries fall inside the OPD2405 display
  // carveout and are therefore not listed separately (VERIFY(OPD2405)).
  {"DDR High 2a",        0xC0000000, 0x393AF000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN}, // -> 0xF93AF000
  {"Display Reserved",   0xF93AF000, 0x06C50000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_THROUGH_XN}, // [OPD2405] framebuffer 0xF93AF000..0xFFFFF000
  {"DDR Tail 4K",        0xFFFFF000, 0x00001000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // [OPD2405] 4 KiB between the 0x6C50000 carveout and 4 GiB
  {"DDR Reserved 0",     0x100000000, 0x040000000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},  // VERIFY(OPD2405): 4 GiB window the template platform's LK did not list as free [TEMPLATE]
  // 0x140000000..0x340000000: second half of the 12 GiB DRAM. The tail
  // carveouts are from the 12 GiB MT6897 reference (TB375FC vendor DTB
  // reserved-memory) because the template ends at 0x240000000 (8 GiB).
  // VERIFY(OPD2405) against /proc/iomem.
  {"DDR Top A",          0x140000000, 0x7FFFE000,  AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN}, // [SAME-SOC] -> 0x1BFFFE000
  {"DramC RK0",          0x1BFFFE000, 0x000002000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // [SAME-SOC] dramc-rk0 0x1_BFFFE000
  {"DDR Top B",          0x1C0000000, 0x17B400000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN}, // [SAME-SOC] -> 0x33B400000
  {"TEE REE",            0x33B400000, 0x02000000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // [SAME-SOC] mblock-27 security_tee_ree
  {"TEE Log",            0x33D400000, 0x00020000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // [SAME-SOC] mblock-26 security_tee_log
  {"DDR Top C",          0x33D420000, 0x003E0000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN}, // [SAME-SOC] -> 0x33D800000
  {"Unmap2",             0x33D800000, 0x00200000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // [SAME-SOC] mblock-19 unmap2
  {"MKP",                0x33DA00000, 0x00200000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // [SAME-SOC] mblock-18 mkp
  {"GZ",                 0x33DC00000, 0x02200000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // [SAME-SOC] mblock-17 gz
  {"ME CmdQ",            0x33FE00000, 0x00100000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // [SAME-SOC] mblock-16 me_cmdq_reserved
  {"DDR Top D",          0x33FF00000, 0x000FE000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN}, // [SAME-SOC] -> 0x33FFFE000
  {"DramC RK1",          0x33FFFE000, 0x00002000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},    // [SAME-SOC] mblock-9 dramc-rk1, ends at 0x340000000

  // Register Regions. [OPD2405] values come from the OPD2405 boot FDT
  // (mt6897.dtsi); [SAME-SOC] from the TB375FC MT6897 reference; the rest
  // are [TEMPLATE] and still need a VERIFY(OPD2405) pass.
  {"GIC Distributor",    0x0C400000, 0x00040000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},  // [OPD2405] (template 0x0C000000 is mediatek,gic500 here)
  {"GIC Redistributor",  0x0C440000, 0x00200000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},  // [OPD2405] (template 0x0C040000)
  {"Top Ck Gen",         0x10000000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},  // VERIFY(OPD2405) [TEMPLATE]
  {"Infra Cfg AO",       0x10001000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},  // VERIFY(OPD2405) [TEMPLATE]
  {"Pericfg",            0x10003000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},  // VERIFY(OPD2405): mt6897.dtsi has pericfg_ao at 0x11036000 [TEMPLATE]
  {"Pinctrl",            0x10005000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},  // VERIFY(OPD2405) [TEMPLATE]
  {"SPM",                0x10006000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},  // VERIFY(OPD2405) [TEMPLATE]
  {"AP Mixed",           0x1000C000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},  // VERIFY(OPD2405) [TEMPLATE]
  {"UART0",              0x11001000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},  // [OPD2405] IRQ SPI 250
  {"UART1",              0x11002000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},  // VERIFY(OPD2405) [TEMPLATE]
  {"Disp PWM0",          0x1100E000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},  // [OPD2405] disp_pwm0
  {"UFS PHY",            0x112A0000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},  // [OPD2405] ufsphy
  {"UFS Host",           0x112B0000, 0x00003000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},  // [OPD2405] ufshci size 0x3000, IRQ SPI 168
  {"UFS AO Cfg",         0x112B8000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},  // VERIFY(OPD2405) [TEMPLATE]
  {"UFS PDN Cfg",        0x112BB000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},  // VERIFY(OPD2405) [TEMPLATE]
  {"GPU",                0x13000000, 0x00480000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},  // [OPD2405] gpu@13000000 (Mali-G615 MC6, 0x480000 per mt6897.dtsi)
  {"GPUEB",              0x13C00000, 0x00030000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},  // [OPD2405] gpueb@13c00000
  {"Display MMSYS",      0x14000000, 0x00240000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},  // [OPD2405] dispsys 0x14000000; covers DSI0 0x1400D000.. and DSI1 0x1420D000.. (template size 0x20000)
  {"WatchDog Timer",     0x1C00A000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},  // [OPD2405] wdt@1c00a000 (template 0x1C007000); WDT_MODE at +0x00, WDT_STATUS at +0x0C
  {"Keypad",             0x1C00E000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},  // [OPD2405] kp@1c00e000
  {"PMIC Wrapper",       0x1CC04000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE}   // [SAME-SOC] mt6897 spmi@1cc04000 (template 0x1C804000); VERIFY(OPD2405)
};

VOID
GetMemoryMap (
  OUT EFI_MEMORY_REGION_DESCRIPTOR **MemoryDescriptor,
  OUT UINT8                         *MemoryDescriptorCount)
{
  EFI_PHYSICAL_ADDRESS FdBase      = FixedPcdGet64 (PcdFdBaseAddress);
  UINT64               FdEnd       = FdBase + FixedPcdGet32 (PcdFdSize);
  UINT64               PayloadBase = FdEnd;
  UINT64               StackBase   = PayloadBase + OPD2405_PAYLOAD_SIZE;
  UINT64               HeapBase    = StackBase + OPD2405_STACK_SIZE;

  // The FD window comes from Resources/Configs/opd2405.toml ([uefi_fd]); it
  // must lie inside the LK kernel mblock, at the kernel_addr of the stock
  // vendor_boot header, below the LK DTB reservation. The payload window
  // follows the FD; the stack and heap follow it.
  // VERIFY(OPD2405): the addresses below are the template platform's vendor_boot v4 values.
  ASSERT (FdBase == OPD2405_FD_BASE);
  ASSERT (FdEnd > FdBase);
  ASSERT (StackBase == FixedPcdGet64 (PcdCPUCoresStackBase));
  ASSERT (HeapBase < OPD2405_FD_AREA_END);

  for (UINTN Index = 0; Index < ARRAY_SIZE (gMemoryDescriptor); Index++) {
    EFI_MEMORY_REGION_DESCRIPTOR *Region = &gMemoryDescriptor[Index];

    if (AsciiStrCmp (Region->Name, "UEFI FD") == 0) {
      Region->Address = FdBase;
      Region->Length  = FixedPcdGet32 (PcdFdSize);
    } else if (AsciiStrCmp (Region->Name, "Boot Payload") == 0) {
      Region->Address = PayloadBase;
      Region->Length  = OPD2405_PAYLOAD_SIZE;
    } else if (AsciiStrCmp (Region->Name, "UEFI Stack") == 0) {
      Region->Address = StackBase;
    } else if (AsciiStrCmp (Region->Name, "DXE Heap") == 0) {
      Region->Address = HeapBase;
      Region->Length  = OPD2405_FD_AREA_END - HeapBase;
    }
  }

  // Pass Data
  *MemoryDescriptor      = gMemoryDescriptor;
  *MemoryDescriptorCount = ARRAY_SIZE (gMemoryDescriptor);
}
