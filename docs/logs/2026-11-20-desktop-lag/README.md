# The desktop that took a minute per frame

**RX 7600, macOS 15.8.2 (24H232), 20 November 2026.** The GPU desktop ran at about one frame per minute. The cause was the plug-in's own diagnostics, not the card, not the driver and not the compositor: a debug detector that watches whether the client rewrites the vertex data of the draws it has encoded had no bound.

## What the detector did

The detector was written to answer one question: while a pass is being encoded, does the client rewrite the vertex data of a draw it has already encoded? It kept a list of the snapshots of the vertex data and compared every new draw against every snapshot in the list.

The list was a `static` array of the process and was never cleared. Every draw added one entry, and every draw compared itself with all the entries that were there before it: the cost of a frame grew with the square of the number of draws that had been encoded since the window server started. The list also kept every snapshot in memory, and the plug-in log wrote a line for every comparison that found a difference, opening the log file, writing the line and closing it again for each of them.

## What was measured

| | before | after |
| --- | ---: | ---: |
| frame rate | about 1 frame per minute | 30 flips per second |
| window server memory | 1,069,348 kB | 465 MB |
| growth of `/tmp/rednavi-metal-0.log` | 1.5 MB per second | 1.4 kB per second |
| size of the log file | 1.85 GB | 328 MB, most of it written before the restart |

The first 200 MB of the log held 732,162 `REWRITTEN` lines against 51,124 draws: fourteen comparisons for every draw, and the number grew with every frame.

The diagnostics were only the reason the desktop was slow. They were on because the system domain of `launchd` held `RN_LOG_DRAWS`, `RN_LOG_BUFFERS` and `RN_LOG_FILE`; `launchctl unsetenv` alone does not reach a process that is already running, because the environment of a process is fixed when it is started.

## The change

- The list of the snapshots belongs to the pass that is being encoded: it is cleared when a render pass starts, and it holds at most `RN_SNAPSHOT_MAX` (32) entries. The comparison is now bounded by the pass and not by the life of the process.
- The detector only runs when `RN_LOG_REWRITE` is set. It used to run with `RN_LOG_BUFFERS`, which the compositor's own dump also uses, so the two could not be turned on separately.
- The dump of the buffers of a draw is limited to the first `RN_LOG_DRAWS_MAX` (16) draws of a pass, and the dump of the vertex data at commit time to the same number of draws. One draw of the dump is a kilobyte, and a frame has thousands of draws.
- The plug-in log keeps the file open instead of opening, writing and closing it for every line.
## The seed of the surfaces: a fast path that the preflight caught

The preflight failed on two of its checks after the tree gained commit `32e849b` (`Trust the seed of a surface, and keep the audit of it running`, 21:41), and the failure was not caused by the change above: the tree as it was, built without any of it, failed the same two checks the same way.

That commit made the import path skip the comparison of a surface whose seed did not move since the last sync. The seed is what says whether the content of a surface moved: a writer advances it when it writes. The preflight's `asset-reuse` check writes to the pixels of an IOSurface without advancing its seed, which is exactly the case the fast path skips, and the audit that watches for such a writer compares one surface in `RN_SEED_SAMPLE` (16). The change in the check happens on the third sync, which was not the one that was sampled.

The fix has two parts:

- The seed is trusted only after `RN_SEED_WARMUP` (256) comparisons that found no violation. Before that every surface is compared, so a writer that breaks the rule is caught in its first changes and not in its sixteenth.
- A violation, that is a surface whose content moved while its seed did not, distrusts the seed for the whole process. The audit looks at one surface in sixteen, so another surface may be in the same case, and it would keep a stale frame on the screen.

The live desktop showed no violation at all: the window server's own counters read 1,457 comparisons per five seconds with 245 seeds moved and none with the content moved and the seed still. The fast path therefore stays on there.
