# KryoFlux Stream Checker

A simple KryoFlux stream checker, with an emphasis on Atari ST (DSDD) floppies.

Purpose: build and do some rudimentary checking of floppy images. Also
visualise floppy surface to eyeball for patterns.

Note: Currently under development; don't consider this ready to use yet.

## Outputs

```
disk-analysis -n <prefix> [-o <dir>] [-j <dir>] [-s <file.st>] [-x <file.stx>]
```

- `-o`: extract the files from the disk's FAT12 filesystem
- `-j`: write `disk.json` plus one `flux/<side>-<track>.json` per track
- `-s`: write a `.st` sector image; unreadable sectors are zero-filled
- `-x`: write a Pasti `.stx` image that keeps copy protection (odd sector
  IDs, CRC errors, fuzzy bits, sector timing)
