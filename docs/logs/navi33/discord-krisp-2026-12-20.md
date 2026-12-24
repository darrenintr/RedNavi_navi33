# Discord voice on x86 macOS, 2026-12-20

Discord 0.0.429 on a Ryzen 5 3600 exited twice on the audio thread 9–13 ms after `KrispVADSetup` with 32 kHz, 10 ms frames. The logs show `full_NC` and VAD setup. Calling either `cblas_sdot` or `cblas_sgemm` from the installed x86_64 Krisp module in an isolated process produced `Intel MKL ERROR: CPU 0 is not supported.` and exited with status 1. This machine reports both SSE4.1 and AVX2. The bundled MKL detects Zen but returns BLAS CPU type 0 even when `MKL_ENABLE_INSTRUCTIONS` is set to AVX2.

## Native model tests

A separate, signed Discord 0.0.429 host with a disposable profile, fake capture, and network, microphone and camera access blocked loaded the bundled Krisp SDK 9.9.3.891. The batch input was a synthetic 32 kHz mono WAV. Discord processed it in 48 kHz, 10 ms frames. With Krisp noise cancellation enabled and no Krisp VAD setup, `full_NC`, `small_NC`, `small_NC_8k` and `c6_BVC` each selected the requested model and terminated with the same MKL error. The no-suppression control completed. The test host's auxiliary Chromium processes also logged nested sandbox failures. The native audio tests ran in the main process. No real calls were made in these tests.

## Automatic mode

The voice wrapper checks the CPU at each module load. When macOS reports `GenuineIntel`, SSE4.1 and AVX2 on x86_64, the wrapper leaves Discord's native functions alone. Discord's own Krisp selection then controls the original model and voice activity detection. An AMD brand string, missing features or a failed query keeps the WebRTC fallback. The selector has been exercised with simulated Intel responses. Actual Intel audio processing remains unverified.

With the fallback active, choosing Krisp requests WebRTC High and disables Krisp voice activity detection. The UI can still show Krisp. Standard and Off remain selectable. Only the external voice JavaScript wrapper changes. The native modules, app bundle, Metal driver and account settings are unchanged.

Check the newest versioned installation from the repository root with

```bash
python3 -I tools/rn_discord_krisp.py status
```

To install automatic selection or upgrade from the original forced fallback, run

```bash
python3 -I tools/rn_discord_krisp.py install
```

If native Krisp still causes exits on Intel, force the previously tested fallback with

```bash
python3 -I tools/rn_discord_krisp.py fallback
```

To restore the original wrapper, run

```bash
python3 -I tools/rn_discord_krisp.py remove
```

Fully quit and reopen Discord after changes. The installer verifies the original wrapper and both native module hashes. Removal strips a known suffix only if the remaining bytes match the original. Keep the matching Python and JavaScript files for removal. Discord updates can replace the wrapper or change the module hashes.

## Verification after a CPU change

With Krisp selected, use Discord's microphone test. In the latest session under `~/Library/Application Support/discord/logs`, check `discord_krisp.log` for `KrispNCSetup` and the selected model. Then look for increasing noise canceller frame counts in `discord-webrtc_0` after 10–20 seconds of input. An SDK initialization message alone is insufficient. In fallback mode only the APM counter advances.

The host suite checks mock connections, CPU routing, upgrades and rollback. On AMD the upgraded wrapper was also loaded with Discord's native voice engine and fake capture. Each of three runs switched settings 15 times, then processed the synthetic file. The Krisp request and Standard produced byte-identical 48 kHz output with WebRTC High. Off produced different audio.
