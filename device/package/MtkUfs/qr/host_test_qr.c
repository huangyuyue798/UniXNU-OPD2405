
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "qrcodegen.h"

static uint8_t qrbuf[qrcodegen_BUFFER_LEN_FOR_VERSION(15)];
static uint8_t tmpbuf[qrcodegen_BUFFER_LEN_FOR_VERSION(15)];

int main(void) {
    const char *sample =
        "OPD_SH_OK\n=== WP53 SHELL REPORT ===\nDarwin OPD2405 25.5.0 DEVELOPMENT_ARM64_BCM2837 arm64\n"
        "--- LS_ROOT ---\nApplications\nLibrary\nSystem\nUsers\nVolumes\nbin\ncores\ndev\netc\nopt\nprivate\nsbin\ntmp\nusr\nvar\n"
        "--- MOUNT ---\ndevfs on /dev (devfs, local, nobrowse)\n/dev/disk1s1 on / (apfs, sealed, local, read-only, union, journaled)\n"
        "SH_SCRIPT_DONE\n";
    size_t len = strlen(sample);
    for (int k = 0; k < 4; ++k) {
        size_t chunk = 450;
        size_t off = (size_t)k * 450;
        size_t n = (off < len) ? (len - off < chunk ? len - off : chunk) : 0;
        char hdr[24];
        int hl = snprintf(hdr, sizeof(hdr), "Q%d/4:%u:", k + 1, (unsigned)n);
        memset(tmpbuf, 0, sizeof(tmpbuf));
        memcpy(tmpbuf, hdr, hl);
        if (n) memcpy(tmpbuf + hl, sample + off, n);
        size_t tot = (size_t)hl + n;
        bool ok = qrcodegen_encodeBinary(tmpbuf, tot, qrbuf, qrcodegen_Ecc_LOW, 1, 15, qrcodegen_Mask_AUTO, true);
        int sz = ok ? qrcodegen_getSize(qrbuf) : 0;
        printf("MATRIX %d %d\n", k, sz);
        for (int y = 0; y < sz; ++y) {
            for (int x = 0; x < sz; ++x) putchar(qrcodegen_getModule(qrbuf, x, y) ? '1' : '0');
            putchar('\n');
        }
    }
    return 0;
}
