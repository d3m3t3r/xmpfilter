<p align="center"><img src="./xmpfilter-logo.png"></p>

# XmpFilter

A simple DirectShow source filter powered by [libxmp](https://github.com/libxmp/libxmp)
library for playing MOD/XM/IT/S3M tracker files by a DirectShow based media player
such as [MPC-HC](https://github.com/clsid2/mpc-hc).
Note, modern [Windows Media Player](https://apps.microsoft.com/detail/9wzdncrfj3pt) is NOT
DirectShow based.

## Installation

Download the release package, unpack `xmpfilter.ax` file and run as administrator:
```
  regsvr32 xmpfilter.ax
```

To unregister the filter, run as administrator:
```
  regsvr32 /u xmpfilter.ax
```

## Building

Use [MSYS2](https://www.msys2.org) UCRT64 environment and [Cmake](https://cmake.org)
to build the filter. The required `libxml-lite` library will be downloaded
automatically.
