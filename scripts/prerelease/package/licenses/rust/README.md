# Rust crate notices

This inventory covers the registry crates selected by the locked normal/build dependency graph for the rn-m2v release library on `x86_64-apple-darwin`. It excludes Cargo.lock packages absent from that graph (such as target-specific or development-only packages) and local path dependencies, which are inventoried with their source snapshot separately. Each crate folder contains the original top-level license/notice files extracted from the corresponding Cargo `.crate` archive. The `rust/` directory in the companion source archive contains these crates. Its SHA256SUMS values were checked against Cargo.lock.

| Crate | Version | SPDX expression | Cargo.lock SHA-256 | Included notice files |
|---|---:|---|---|---|
| `ash` | `0.38.0+1.3.281` | `MIT OR Apache-2.0` | `0bb44936d800fea8f016d7f2311c6a4f97aebd5dc86f09906139ec848cf3a46f` | `LICENSE-APACHE, LICENSE-MIT` |
| `block-buffer` | `0.12.3` | `MIT OR Apache-2.0` | `43e7eabd7bc4da18c621ff9b7b3c6709f373bc4894616cdc37a72d4cf98b5e88` | `LICENSE-APACHE, LICENSE-MIT` |
| `cfg-if` | `1.0.5` | `MIT OR Apache-2.0` | `4e7648175b45a9a48536d676f68d918270699102aa8dab5496df06904c914600` | `LICENSE-APACHE, LICENSE-MIT` |
| `cpufeatures` | `0.3.2` | `MIT OR Apache-2.0` | `792875f53bfca91efff5671af88fdc4e2522c9f2252002f23045316c3aaaba4f` | `LICENSE-APACHE, LICENSE-MIT` |
| `crypto-common` | `0.2.2` | `MIT OR Apache-2.0` | `ce6e4c961d6cd6c9a86db418387425e8bdeaf05b3c8bc1411e6dca4c252f1453` | `LICENSE-APACHE, LICENSE-MIT` |
| `digest` | `0.11.3` | `MIT OR Apache-2.0` | `f1dd6dbb5841937940781866fa1281a1ff7bd3bf827091440879f9994983d5c2` | `LICENSE-APACHE, LICENSE-MIT` |
| `hybrid-array` | `0.4.16` | `MIT OR Apache-2.0` | `bddab54b28b8a2c2c8b5c976a5a325b3f166910cf5b0f64f0a415e9317072a89` | `LICENSE-APACHE, LICENSE-MIT` |
| `itoa` | `1.0.19` | `MIT OR Apache-2.0` | `3bd1574e617a9a6c1f8f8181bd7e841e1f20e4277607ef28945765188d6284d4` | `LICENSE-APACHE, LICENSE-MIT` |
| `libc` | `0.2.192` | `MIT OR Apache-2.0` | `8cccbe505377e09edd634cc071be482879f2a2c6e8503a71693da34dba924308` | `LICENSE-APACHE, LICENSE-MIT` |
| `libloading` | `0.8.9` | `ISC` | `d7c4b02199fee7c5d21a5ae7d8cfa79a6ef5bb2fc834d6e9058e89c825efdc55` | `LICENSE` |
| `memchr` | `2.8.4` | `Unlicense OR MIT` | `4566d79b1fa17cb1520b5ec00f8d8865b2121b8e2e27a6ebbac504f45d86eb36` | `COPYING, LICENSE-MIT` |
| `serde_core` | `1.0.230` | `MIT OR Apache-2.0` | `10d1b8f4d9b0d838d1d99669695e4f1624eee663c864b8082bf19e9ee97d9d28` | `LICENSE-APACHE, LICENSE-MIT` |
| `serde_json` | `1.0.157` | `MIT OR Apache-2.0` | `debc07d7854b58dfc9e9b75c1ed833dbc8fa7e5a1458fc0c7e33d217567eb9cc` | `LICENSE-APACHE, LICENSE-MIT` |
| `sha2` | `0.11.3` | `MIT OR Apache-2.0` | `820083d430c52864bf834423fc988cbcf61685d6f9d22a765a64e3f6cfe3521c` | `LICENSE-APACHE, LICENSE-MIT` |
| `typenum` | `1.20.1` | `MIT OR Apache-2.0` | `b6f5e870be6c3b371b77fe0ee0bafb859fa4964b4404c27de1d380043c4dda20` | `LICENSE, LICENSE-APACHE, LICENSE-MIT` |
| `zmij` | `1.0.23` | `MIT` | `29666d0abbfad1e3dc4dcf6144730dd3a3ab225bbbdac83319345b1b44ccfc1b` | `LICENSE-MIT` |

## Scope and source identity

The graph was enumerated with Cargo in offline locked mode for `x86_64-apple-darwin`; no compilation was performed. Local path packages (`rn-m2v`, `metal2vulkan`, `metal2vulkan-air`, and `metal2vulkan-runtime`) are deliberately not duplicated here. Their source snapshot and dual-license notices are tracked by the parent Rust/runtime inventory. The `.crate` files are package source inputs, not build outputs.

Each license expression gives the crate-declared option set. Where an expression is `MIT OR Apache-2.0`, both notice texts are preserved. `memchr` also preserves its `COPYING` file for the Unlicense option. The crate archives contain the full package source and any additional package notices.
