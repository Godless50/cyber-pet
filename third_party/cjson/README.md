# cJSON (vendored, host builds only)

- Upstream: https://github.com/DaveGamble/cJSON, version 1.7.18 (MIT, see `LICENSE`).
- Copied byte-for-byte from the ESP-IDF v5.5.1 submodule `components/json/cJSON`
  (commit 8f2beb57ddad1f94bed899790b00f46df893ccac), files `cJSON.c`, `cJSON.h`, `LICENSE`.
- Used only by host builds (`components/cp_harness/host`, `tools/cph_cli`). ESP-IDF builds use the
  bundled IDF `json` component instead, so firmware and host run the same cJSON version.
- Not modified. Do not edit; update by copying a newer IDF snapshot.
