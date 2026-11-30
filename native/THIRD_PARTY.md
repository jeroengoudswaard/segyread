# Third-party code used by TraceLab

Besides Qt (LGPL, linked dynamically; see the Qt licence files in the
packages) TraceLab builds with the libraries below. None of their sources
are stored in this repository: CMake fetches them at a pinned version.

## OpenZGY (reading ZGY volumes)

- Origin: https://community.opengroup.org/osdu/platform/domain-data-mgmt-services/seismic/open-zgy
  (OSDU / The Open Group; originally Schlumberger).
- Version: git commit `fde150997cf67fd14f27a09afb7994c64826ae49`
  (master, 2026-11-30), pinned in `native/cmake/openzgy.cmake`.
- Licence: Apache License 2.0 (`LICENSE.txt` in that repository). Allows
  use, modification and redistribution in binary form, with the licence
  text and NOTICE kept with the distribution.
- How it is built: the C++ reader/writer sources (`native/src`, the same
  list as its own Visual Studio project) compiled into TraceLab as an
  object library, `OPENZGY_STATIC`, with ZFP compression (`HAVE_ZFP`) and
  without the cloud (seismic store) back end. Windows (MSVC) and Linux
  (GCC); no DLL to ship.
- Compressed (ZFP) ZGY files are read.
- Switch off with `-DSEGY_WITH_ZGY=OFF`; offline builds pass
  `-DFETCHCONTENT_SOURCE_DIR_OPENZGY=<local clone>`.

## ZFP 0.5.5 (compression used by OpenZGY)

- Origin: https://github.com/LLNL/zfp, the copy OpenZGY ships as
  `external/zfp-0.5.5.tar.gz` (so the two always match).
- Licence: BSD 3-Clause (`external/zfp-0.5.5-license.txt` in OpenZGY).
- Built as a static library with OpenZGY.

## For comparison only (not built into TraceLab)

- pyzgy (https://github.com/equinor/pyzgy, Apache-2.0), with the pure
  Python OpenZGY reference implementation it bundles: used to check the
  C++ reader's results and speed (see native/README.md, "ZGY").
