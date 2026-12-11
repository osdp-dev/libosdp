---
release_date: 2026-12-11
release_version: v4.0.1
---

Quick followup release for the major release

## Enhancements

- 5f2b772 doc: Add the .NET section
- 6a8bea3 doc: Move multi-part contracts out of the API reference
- 1839e4c file: Open a transmitted file on the refresh after its submit

## Fixes

- 06dbb9d pd: Refuse plaintext commands after a secure session
- c0d3460 cp: Wait out a command's transmit time for its reply
- acf4c72 cp: Retry a command whose reply fails its CRC
- f1fd6bd pd: Keep the line speed on a COMSET to an unsupported rate
- d73f98f build: Fix installed C++ and pkg-config consumers
- a818973 release: Check registry trusted publishers before building
