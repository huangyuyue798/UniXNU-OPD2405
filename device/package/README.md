# package/ - device package layer

This directory holds the device package definition consumed by `scripts/package.sh`.
Kept minimal at bootstrap stage; populated as milestones land.

- `overlay/` - files overlaid into the boot image (git-ignored binaries live here; only text/config committed).
- `firmware/` - git-ignored; vendor firmware extracted from stock image.

Add package fragments here rather than editing `scripts/package.sh` (upstream, do not modify).
