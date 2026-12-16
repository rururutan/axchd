# axchd

64-bit Susie archive plug-in for files stored inside CHD disk images.

Supported filesystems:

- ISO9660 in CD-ROM CHDs (MODE1 and MODE2 raw sectors)
- Multi-track CD-ROM and GD-ROM CHDs. ISO9660 files are grouped under
  `TrackNN\`, data tracks are exported as `TrackNN.bin`, and CD-DA
  tracks as 44.1 kHz, 16-bit stereo PCM `TrackNN.wav`.
- FAT12, FAT16, and FAT32 in unpartitioned or MBR-partitioned HDD CHDs

The plug-in statically embeds libchdr from a Git submodule. It does not require
`chdman`, mounting software, or a runtime `chdr.dll`. Both filename and memory
image input are supported by the Susie API.

`GetFileInfo` and `GetFileInfoW` are implemented for file-manager virtual
folder integration. They accept both `\\` and `/` as path separators and
honor the Susie case-insensitive filename flag.

## Build

```powershell
git submodule update --init --recursive
cmake -S . -B build -A x64
cmake --build build --config Release
```

The output is `build/Release/axchd.sph`.

## Limitations

Only ISO9660 and FAT filesystems are enumerated. Proprietary arcade HDD
filesystems, UDF, HFS, ext, and NTFS are not interpreted as archives.

Track exports contain the program area. Stored pregaps, GD-ROM padding,
CHD alignment frames, and subchannel bytes are omitted. The plug-in
does not generate CUE or GDI descriptors.

libchdr is distributed under its BSD 3-Clause license. See
[`third_party/libchdr/LICENSE`](https://github.com/rtissera/libchdr/blob/72db197125ab29f1ef3bec4066884ec0e10851c8/LICENSE).
