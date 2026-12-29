#ifndef _PLATFORM_REGISTERS_H_
#define _PLATFORM_REGISTERS_H_

//
// WatchDog Timer Values
//
// VERIFY(MT6897): MT6835 value, needs MT6897 datasheet/DTB confirmation.
// 0x22000000 is the MediaTek top-RGU WDT_MODE register value with WDT_EN
// (bit 0) clear, i.e. the same "stop the watchdog" value the MT6835 family
// and LK use. It is written to the first word of the platform memory-map
// region named "WatchDog Timer". [FDT] OPD2405 WDT is at 0x1c00a000, so the
// platform memory map must register that address under the exact name
// "WatchDog Timer", otherwise DisableWatchDogTimer() silently returns and
// the watchdog keeps running into DXE / XNU.
//
#define WDT_MODE_KEY                   0x22000000

#endif /* _PLATFORM_REGISTERS_H_ */
