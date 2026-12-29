# RedNavi for Radeon RX 7600 · Tahoe developer preview

Experimental Intel macOS driver for **RX 7600 / Navi 33 (1002:7480)**. The reference host ran macOS Tahoe 26.7.4 (25G429), Darwin 25, x86_64, at 1920 × 1080 and 100 Hz. This is a manual OpenCore developer installation. A failed installation may leave the display unusable.

## Before you start

- Keep a bootable rescue EFI, a separate display path and working SSH access. Back up your complete EFI and system before making changes. Use a test machine.
- The host must already be configured for experimental third-party kernel extensions, with compatible SIP settings, AMFIAnchor loaded, and your own local three-certificate chain. This package carries ad hoc signatures for integrity checks. It includes no signing keys, personal EFI configuration or Apple notarization.
- Install the Xcode command-line tools, Python 3.9 or later and rcodesign 0.29.0. The local CA directory must contain `leaf.key.pem`, `leaf.cert.pem`, `intermediate.cert.pem` and `root.cert.pem`. Keep it private and outside the EFI and release directory.
- Use this set together. The installer supports the RedNavi AMFIAnchor path for live Metal installs. The older V0.1 installation switches for changing AMFI settings do not apply. The installer does not configure SIP, provision your CA or install AMFIAnchor.
- Check the archive SHA-256 against the published value before extracting. Run the following commands from the extracted directory. Review the scripts and the preview before deciding to install.

## Components

| Item | Version | Destination |
| --- | --- | --- |
| RedNaviNavi33P4.kext | @P4@ | OpenCore EFI/OC/Kexts and Kernel → Add |
| RedNaviFB.kext | @FB@ | /Library/Extensions |
| RedNaviAccel2.kext | @ACCEL@ | /Library/Extensions |
| RedNaviMTLDriver.bundle | @METAL@ | /Library/GPUBundles |

The included `tools/mtl_probe` and `tools/rn_smu_metrics` are diagnostics. See VERSION.txt for UUIDs, source commits and build settings. The metadata directory records the Metal input hashes.

## Preview and install

Mount and verify your intended OpenCore EFI beforehand. Replace the example EFI mount and signing program paths with your actual paths. The installer accepts an EFI mount containing either OC/config.plist or EFI/OC/config.plist.

```sh
shasum -a 256 -c SHA256SUMS
EFI="/Volumes/EFI"
RC="/path/to/rcodesign"
CA="$HOME/.rednavi-anchor-ca"
bash ./install.sh --dry-run --efi "$EFI" --ca-dir "$CA" --rcodesign "$RC"
```

Review the planned boot arguments, OpenCore configuration and destination. Resolve any errors or conflicts first. When ready, the following command updates system files and the selected EFI.

```sh
sudo /bin/bash ./install.sh --efi "$EFI" --ca-dir "$CA" --rcodesign "$RC"
```

The installer signs nested libraries, refreshes the runtime digest and seals the Metal bundle. It checks the on-disk FB and Accel2 UUIDs against the formal Auxiliary Kernel Collection. It can update the selected EFI's P4 entry, kext and boot arguments. The Finder install launcher previews the /Library operation and leaves EFI management to you. Use the explicit command above for EFI updates.

Installation is component-by-component. If any step fails, **do not reboot into a mixed set**. Check the error, the backup paths and the status of the EFI and kernel collection. Review your configuration with a matching OpenCore validator. Reboot only after the complete installation succeeds. After boot, `bash ./status.sh` shows loaded kexts and bundle information. Installed files alone do not prove that WindowServer loaded this driver.

## Recovery

Boot the rescue configuration if necessary. A new installation writes a per-operation record under `/Library/RedNavi/Backups`. Preview restoration before running the second command.

```sh
bash ./uninstall.sh --restore-latest --dry-run
sudo /bin/bash ./uninstall.sh --restore-latest
```

The latest compatible record restores changed /Library components and removes components that were absent beforehand. It checks signatures and refuses mismatched or already-restored transactions. Old ungrouped backups require manual recovery. **Restore the matching EFI separately** using your complete backup or the saved files in OC/RedNavi-Backups. Review the recovered config and verify the kernel collection before booting. A plain uninstall removes the components instead of restoring the prior version. The EFI option on uninstall disables the driver entry and is separate from restoration.

## Scope

- Chrome decoder registration is conservative when shared RedNavi control files exist. Keep those files intact. A local build can incorporate their policy.
- This portable profile omits build-user-specific Simulator and icon-service registration. Experimental MetalFX components are included. Support depends on the client and workload.
- The standalone recorder and stream encoder are outside this archive. System screen recording may still use software encoding.
- Validation of this archive covers the build, integrity checks and a staged install. It does not establish live display or game performance.

See `licenses/THIRD_PARTY_SOURCES.md` and the companion source archive for dependency details.
