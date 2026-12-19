# Fork status notes (rhammock1/cariboulite)

Known issues found in the upstream code, and what this fork does about them.
`stable` is the fork's default branch (upstream `main` plus fixes); feature
branches start from it.

## Known issues

| issue | where | status |
|---|---|---|
| Soapy `setSampleRate()` sets 1.333 MS/s for 400k, 500k, 666.67k, 800k and 1M. A stray block after `if (rate == 1333000) fs = 1333khz;` always runs, so `fs` becomes 1.333 MS/s (with the 1333000 deprecation warning) unless a later check matches 4e6/3, 2e6 or 4e6. Only 1.333M, 2M and 4M worked through Soapy. Introduced upstream in `3276165`. | `software/libcariboulite/src/soapy_api/Cariboulite.cpp`, `setSampleRate()` | fixed on `stable`: the `if` now guards the block. The C API (`cariboulite_radio_set_rx_samp_cutoff()`) was not affected. Not yet tested on hardware. |
