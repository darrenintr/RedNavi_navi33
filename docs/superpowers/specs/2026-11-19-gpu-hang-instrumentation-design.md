# The GPU hang: instrumentation, reproduction, and the road to 60 fps

> **For agentic workers:** the implementation plan for this design goes to
> `docs/superpowers/plans/2026-11-19-gpu-hang-instrumentation.md` and is written with
> the `writing-plans` skill. Do not start the work from this document alone.

**Goal:** find out why the graphics queue of the RX 7600 stops in the middle of a
compositor frame, and get the desktop of the card back to 60 confirmed flips a second
without losing the window server to it.

**Architecture:** the work is in three parts. The first is a recorder inside the Metal
plug-in that writes down what the last command buffers drew and what the kernel said
about the card at the moment the fence wait gave up. The second is a switch that lets the
capability answers of the plug-in be changed from the outside, so that a suspect can be
tested without a rebuild. The third is the repair, which is decided by what the recorder
finds, and the reduction of the per-frame cost that keeps the frame at 31 a second.

**Tech stack:** Objective-C for the Metal plug-in (`RedNaviMTL/`), C for the Vulkan layer
(`RedNaviMTL/rn_vk.c`), a small C module for the recorder so that it can be tested on the
host (`tests/host/`), and the IORegistry of the probe for the state of the card.

---

## 1. What is established

Everything in this section was read out of the logs of the machine on 2026-11-19. It is
not a hypothesis.

### 1.1 The chain that ended the session

The desktop of the card ran from 19:52:37 in the window server 911. The plug-in logged
its work every five seconds. At 19:58:06.513 it wrote:

    command buffer failed: render submission failed (7)
    commit: 195 command buffers in 5 s, 54.08 ms each on average, 9046.61 ms at worst

One command buffer took **9046 ms**. That number is the bounded wait of the plug-in: an
eight second fence wait (`submit_timeout_ns`) and a one second recovery wait
(`recovery_timeout_ns`) in `resolve_fence_wait` (`RedNaviMTL/rn_vk.c`). When the second
wait also fails, `resolve_fence_wait` sets `vk->deviceFailed` and answers
`RN_VK_UNCONFIRMED`, which is the 7 of the message. The command buffer that took nine
seconds was one the GPU never finished.

From that moment every command buffer of the window server failed at once:

    19:58:06.513 command buffer failed: RADV is not available
    19:58:06.530 command buffer failed: RADV is not available
    19:58:06.553 command buffer failed: RADV is not available

`commitBodyWithFrame:` checks `rn_vk_device_failed(vk)` before it does anything else
(`RedNaviMTL/compute.m`), so every frame from then on failed in 0.01 ms and the picture
on the screen stayed where it was. The compositor never got another frame.

The window server died at 19:59:24 and the machine rebooted. The launch daemon
`com.rednavi.gpu-desktop-boot` started the window server again at 20:00:21 with the card
driving the display, and that one died eleven seconds later, at 20:00:32. The watchdog
counted three window server changes inside ten minutes, wrote `/Users/Shared/rednavi-off`,
put the switches of CoreDisplay back to false and asked for a reboot, which happened at
20:00:38. That is the "the rendering crashed twice" of the user: one hang, and the same
hang again on the first try after the reboot.

### 1.2 What the hang is not

* **Not the cross client interleaving.** The empty frame of the concurrent run
  (`docs/M6_ACCEL_HANDOFF.md`, the section "The empty frame of the concurrent run") was
  caused by a job of another client coming between the preamble and the command stream of
  a frame. That was fixed in `957280b` by carrying the whole chain of the job in one
  submission, which raised `RN_UAPI_VERSION` to 15. The plug-in in
  `/Library/GPUBundles/RedNaviMTLDriver.bundle` carries the bridge rebuilt on 2026-11-19
  19:14 (it has the `ib_begin` / `ib_end` tracing), and the handshake of the bridge
  refuses a different version, so the kext and the bridge on the card both speak 15. The
  fix is on the card.
* **Not the bindless descriptors.** The translator's bindless-all mode puts the textures
  of a shader in a heap in descriptor set 2, which the plug-in does not bind; the shader
  then reads its descriptor at address zero, the first hub reports a read of page zero by
  the data cache of the shader (`0x10153c`), and no reset brings the queue back
  (`RedNaviMTL/rn_air.c`). That mode is closed: `RN_AIR_NO_BINDLESS_ALL` is set in the
  environment of the translator before its entry points are published, and the mode is in
  the key of the cache, so the modules of the other mode are not used.

### 1.3 What the hang is

Not known. The user was not doing anything at 19:57:57; the desktop hung on its own, in
the steady state, with nothing but the wallpaper and the menu bar on the screen. So the
hang is not a property of one of the animations. It is a property of the ordinary path.

### 1.4 What the evidence cannot tell us

The state of the card is published in the IORegistry of the probe: `navi33-mmhub-vm`
carries `gfx_fault_status` and `gfx_fault_addr_lo/hi`, `navi33-gfx-queue` carries
`fault_status` and `fault_lo/hi`, `navi33-queue-stall` carries `stalls`, `lost`,
`mes_resets` and `refused_resets`, and `navi33-vm` carries `map_rollbacks`. **All of that
died with the reboot at 20:00:38.** A snapshot taken after the crash cannot be attributed
to the frame that hung. The recorder has to take the snapshot at the moment of the
timeout, before the process dies.

---

## 2. Constraints

* **A hung graphics queue cannot be recovered on this card.** `RN_UC_QUEUE_RESET` is
  refused on Navi 33 with `RN_UC_RESET_UNSUPPORTED` (0xfe) and nothing is touched; the
  driver of the native path says in so many words that it cannot recover a queue that is
  stuck in the hardware. There is therefore no software fallback for a hang: the only
  defence is not to cause one, and to keep the machine from turning a hang into a reboot
  loop.
* **The window server writes to `/private/tmp`, `/private/var/tmp` and
  `/Library/Logs/WindowServer` and nowhere else.** `/Users/Shared` is not writable by it,
  so the recorder writes its file under `/private/tmp`. (The trace pictures of the
  plug-in already go to `/private/var/tmp`, so that path works as well.)
* **The window server has no environment of its own** that the plug-in can read, so every
  switch of the plug-in is a file under `/Users/Shared`, the way `rednavi-off` and
  `rednavi-dcn-direct` already are.
* **The GPU is the only display device on this machine.** A hang is recovered through the
  USB EFI, so the trial needs a machine that can be reached another way.
* **Restarting the window server ends the session that runs it.** Every live trial costs
  one session.

---

## 3. Goal and non-goals

**Goal.** A hang produces one file that says what the GPU was doing when it stopped and
what the kernel saw, so that the repair is a decision and not a guess.

**Non-goals of this stage.**

* Not to make the window server survive a hang. That is a separate change, and it is
  worth nothing on this card until the hang itself is understood: a dead queue cannot
  draw a frame, so the best the plug-in could do is leave the last picture on the screen.
* Not to change what the plug-in can do. The capability switch changes only what the
  plug-in *claims*, and only for the trial.
* Not to touch the kext. Every part of this stage is in `RedNaviMTL/`, so that a trial
  costs a bundle install and a window server restart, not a reboot.

---

## 4. The design

### 4.1 The recorder

A new module, `RedNaviMTL/rn_hang.h` and `RedNaviMTL/rn_hang.c`, plain C with no
Objective-C in it, so that the host can test it. It holds two things.

**What is in flight.** The fence wait is inside the commit body (the default path is synchronous: `rn_vk_render_batch_finish` waits for the fence where the batch was submitted), so **the records of the command buffer that hung are alive at the moment the wait gives up**. The recorder therefore does not need to guess which command buffer it was: it holds the records of the command buffer that is in flight, and the dump describes them. What the recorder keeps besides that is a short digest of the last submissions (the names of the pipelines they drew with), so that the file also shows what the command buffers around the one that hung did.
the serial of the submission, the number of render passes, and for each pass the colour
attachments (width, height, pixel format, whether it is an IOSurface, whether it is
cleared or loaded, whether it is stored), the depth attachment, and the draws. Each draw
records the names of the vertex and fragment functions, the vertex count, the instance
count, the primitive type, the cull mode, the viewport and the scissor, and the textures
that were bound in each stage (width, height, format, texture type, whether it is an
IOSurface, the pitch of its rows).

The records are put into the recorder at the start of the commit and taken out of it at the end, on every path out of the commit. The digests are kept in a ring of sixty-four entries, and nothing is allocated on the path of a frame: the recorder holds its memory from the moment it is made.

**The dump.** A function that writes the ring to a file and returns the name of the file.
The file is `/private/tmp/rednavi-hang-<pid>-<seconds since the epoch>.log`. It is
written with plain text, one item per line, so that it can be read with `grep` and
`awk`. The same text goes to the unified log, because the file can be lost with the
machine and the log can be lost with the process, and a hang is worth having twice.

**The latch snapshot.** A function that reads the properties of the probe out of the
IORegistry (`IOServiceGetMatchingService` for `RedNaviProbe`, then
`IORegistryEntryCreateCFProperty` for `navi33-mmhub-vm`, `navi33-gfx-queue`,
`navi33-queue-stall` and `navi33-vm`), flattens the dictionaries and writes them into the
same file. The pattern of reading a property of the probe is already in the plug-in
(`rn_direct_scanout_connection`).

**Where it is called.** `resolve_fence_wait` in `RedNaviMTL/rn_vk.c` is the one place
where the plug-in learns that the GPU has stopped: it is where the first wait has already
run for eight seconds and the recovery wait has failed. The recorder has to run there,
*before* `vk->deviceFailed` is set, because after it the plug-in answers everything with
"RADV is not available" and the reason is gone.

The Vulkan layer does not know about the Metal records, so the two are joined by a
callback: `rn_vk_set_hang_reporter(fn, ctx)` in `rn_vk.h`, and the plug-in installs a
function that asks the recorder for the ring and writes the file. The callback carries the
path of the wait, the serial of the submission, and the two Vulkan results.

**What the file has to answer.**

1. Did the hub report a fault? `gfx_fault_status` and `gfx_fault_addr_lo/hi` say it, and
   the difference matters: a fault with an address is a shader that read something it
   should not have read, a fault without one is something else; no fault at all with a
   queue that does not move is a wait that never ends.
2. Which draw was the last one? The ring says which pipeline, which textures and how many
   vertices, so that the next step can be taken to that one draw.
3. Which surface was it writing? The ring says so, and the recorder also says whether
   that surface is an IOSurface and whether it is the one that goes to the scanout.

### 4.2 The capability switch

The plug-in answers a long list of capability questions, and CoreAnimation reads the
answers to decide which code path it takes. The plug-in claims the Apple 1 and 2
families, the common families 1 to 3 and Metal 3, and it answers yes to a list of
features that it has never been audited against (the table in `compute.m`, and the note
in `docs/M6_ACCEL_HANDOFF.md` that says the families "have not been audited against the
feature tables of Apple"). A feature that is claimed and not implemented is a path that
CoreAnimation takes and the plug-in does not handle: that is the most likely home of a
wrong picture, and the most likely home of a shader that reads an address it should not.

So the answers have to be changeable from the outside, without a rebuild and without a
reboot. A file under `/Users/Shared` holds the change:

* `/Users/Shared/rednavi-caps-off` — one capability name per line; every name in it is
  answered no instead of yes.
* `/Users/Shared/rednavi-caps-on` — one capability name per line; every name in it is
  answered yes instead of no.
* `/Users/Shared/rednavi-caps-family` — a single number: the only GPU family the plug-in
  claims, in the numbers `supportsFamily:` uses (`2001` is Mac1, `2002` is Mac2,
  `3001` to `3003` are the common families, `5001` is Metal 3). `2001` is the oldest and
  the simplest, and the one the plug-in is least likely to claim a feature of.

The plug-in reads the three files when it starts and re-reads them at most once a second
after that, so that a change takes effect on a running desktop. The reload happens on the
path of the commit, which runs about sixty times a second; the check is a timestamp and
not a syscall. The gate of the plug-in (`/Users/Shared/rednavi-on` and
`/Users/Shared/rednavi-off`, read at the start of every process) is the pattern these
three files follow.

The capability questions themselves are asked hundreds of times a second, so they must not
read a file each time: the answers come out of a table that the reload fills.

### 4.3 The trial

The division of the work: the user operates the desktop, the agent reads the logs. The
agent cannot click on the machine (the helper for that is not allowed to use the
accessibility interface) and restarting the window server ends the session of the agent.

```
make
sudo sh scripts/rn_stage_mtl_bundle.sh build/Release/RedNaviMTLDriver.bundle
sudo killall -9 WindowServer
```

The off gate has to be gone for the desktop of the card to come up, and the daemon that
starts it has to be armed again:

```
sudo rm -f /Users/Shared/rednavi-off
sudo sh scripts/rn_gpu_desktop.sh boot on
```

After the window server comes back the user uses the desktop the way it is used, and
tries the minimise animation and the application launcher as well. When the hang comes,
the agent reads:

```
ls -lt /private/tmp/rednavi-hang-*.log
```

and the state of the card, which is still there because the machine did not reboot:

```
ioreg -rn RedNaviProbe -l -x | grep -E 'navi33-(mmhub-vm|gfx-queue|queue-stall|vm)'
```

### 4.4 The repair

The repair is decided by the recorder and is not part of this design. What is designed
here is the decision:

* **The hub reported a fault with an address.** The draw that hung is named. The next
  step is to reproduce that draw alone (the offscreen harness of the repository can run a
  scene of the compositor's own shaders) and to see what about it the card cannot do: a
  format that the plug-in maps wrong, a binding that is not what the shader reads, a
  descriptor that the shader takes from a set that is not bound. The fix is in the plug-in
  or in the translator.
* **The hub reported no fault and the queue did not move.** The wait never ended. The
  candidates are the dependency between the frames (the event that a frame waits for is
  never signalled), the scanout lease (a slot that is never given back), and the two
  slots of the frame overlap. The recorder says which of them was in flight.
* **The hang came with a capability answer that changed.** The capability switch says
  which one. The fix is either to implement the feature or to stop claiming it.

### 4.5 The performance

The frame is 32 ms and the desktop is 31 a second. The plug-in takes 7.9 ms of that
frame; the rest, about 24 ms, is the compositor's own work on the processor. That number
is what decides the shape of the work: **even a plug-in that did nothing would leave the
frame at 24 ms, which is 41 a second.** The 60 a second goal is therefore not a matter
of making the plug-in faster, it is a matter of making the compositor take a cheaper path,
and the compositor's path is chosen by the answers of the plug-in.

That is why the capability switch is not only a debugging tool. The two work together:
the switch finds the capability that costs the frames, and the plug-in then either
implements it or stops claiming it.

The cost the plug-in does pay is known and measured (the trace of 2026-11-19, 65
seconds, 132547 events):

| Stage | Count | Mean | Total | Bytes |
| --- | --- | --- | --- | --- |
| `compare` | 13597 | 2.02 ms | 27.5 s | 104.4 GB |
| `writeback` | 4123 | 2.24 ms | 9.2 s | 33.9 GB |
| `readback_gpu_sample` | 4570 | 1.84 ms | 8.4 s | 37.6 GB |
| `allocation` | 1622 | 2.83 ms | 4.6 s | 780 MB |
| `mirror_copy` | 13685 | 0.24 ms | 3.2 s | 6.4 GB |

The comparison is the largest single item: the compositor draws about 6.8 surfaces a
frame, each of them about 7.7 MB, and every one of them is compared against its host copy
before it is decided whether it has to be copied. That is 52 MB of comparison a frame and
104 GB in the measurement.

The comparison is the authority on purpose: the seed of an IOSurface is not trusted,
because a writer has been seen changing the pixels without advancing the seed. The cost
stays until the writers of the surfaces are known. **The recorder is also what settles
that question.** It adds to the comparison a sampled record of the seed before and after
the comparison, of how many rows changed and of how many bytes were compared. With that,
the question "does the seed move when the content moves?" is answered by measurement
rather than by the note in the code, and the comparison can then be skipped for the
surfaces whose writer is known.

Three changes are designed here. The first one is **not** worth it, and the measurement says so: the comparison moved 104.4 GB and the copy 6.4 GB, so almost nothing changes. A pass that copied every row in order to save the second read of six percent of the rows would cost more than it saves. The win is in not comparing.

1. **Not merging the comparison and the copy.** `rn_copy_texture_rows` reads the source twice for a surface that changed: once for the comparison, once for the copy. Merging them looks like the cheapest of the three changes, but the measurement is against it: the comparison moved 104.4 GB and the copy 6.4 GB, so the rows that change are six percent of the rows and a pass that copies every row would cost more than the second read it saves. This change is dropped.
2. **The comparison only for the surfaces that can have changed.** With the seed audit
   of the recorder, the surfaces whose writer always advances the seed are compared only
   when the seed moved. The surfaces whose writer does not are compared as they are now.
3. **The capability answer that costs the frames.** Measured by the switch: with the
   memoryless render targets answered yes, CoreAnimation would not have to make the
   round trip through an IOSurface at all. That is not a change the plug-in may make
   before it implements memoryless render targets, which is why it is the switch and not
   a patch.

---

## 5. Files

| File | Change |
| --- | --- |
| `RedNaviMTL/rn_hang.h` | New. The recorder's interface: the records in flight, the digests of the submissions, the dump. |
| `RedNaviMTL/rn_caps.h` | New. The switch of the capability answers: the three files under `/Users/Shared` and the answers they give. |
| `RedNaviMTL/rn_hang.c` | New. The recorder. Plain C, no Objective-C, no IOKit. |
| `RedNaviMTL/rn_caps.c` | New. The switch of the capability answers. Plain C. |
| `RedNaviMTL/rn_vk.h` | New: `rn_vk_set_hang_reporter`, and the type of the callback. |
| `RedNaviMTL/rn_vk.c` | The callback is called in `resolve_fence_wait` before `deviceFailed` is set. |
| `RedNaviMTL/compute.m` | The ring is filled in the commit body; the reporter is installed; the capability answers come out of a table that the switch fills; the seed audit is written into the comparison. |
| `tests/host/metal_hang_test.c` | New. The host test of the recorder. |
| `tests/host/metal_caps_test.c` | New. The host test of the switch. |
| `Makefile` | New target `test-metal-hang`. |

Nothing outside `RedNaviMTL/` changes, and the interface version does not move: the
recorder is inside the plug-in and speaks to the kernel only through the IORegistry.

## 6. Tests

* **The recorder, on the host.** The ring holds four entries and wraps around; the oldest
  entry is the one that is dropped; a dump of an empty ring is still a well formed file;
  the seed audit counts what it is told to count.
* **The capability switch.** The table of answers is filled from the three files; a name
  in `rednavi-caps-off` is answered no; a name in `rednavi-caps-on` is answered yes; a
  family number narrows `supportsFamily:`; a file that is not there changes nothing.
* **The reader of the properties.** The flattening of the four dictionaries of the probe
  into text is tested with the dictionaries of a recorded run, so that the format of the
  file is known before a hang happens.
* **The existing tests.** `make test`, `make test-metal-pipeline`,
  `make test-metal-descriptor-pool` and `make test-metal-command-lifecycle` have to keep
  passing. The recorder must not change the path of a frame: the counters of the commit
  line are compared before and after.

## 7. Safety

* The trial runs on a machine whose display does not depend on the card being alive,
  with SSH on and a USB copy of the EFI without the kexts.
* The off gate is the way back and it is made over SSH without a password.
* The recorder writes one file per hang, in `/private/tmp`. It never writes to the
  device, and it does not touch the card.
* The capability switch changes only what the plug-in claims. A wrong answer can make the
  picture wrong; it cannot make the card hang in a way the switch did not already allow.

## 8. Open questions

1. Is the hang a fault of the hub or a wait that never ends? The recorder answers it.
2. Which capability, if any, correlates with it? The switch answers it.
3. Does the seed of an IOSurface move when its content moves? The seed audit answers it.
4. Which writer is the one that changes the pixels without advancing the seed? The seed
   audit, together with the surface identities of the ring, answers it.
5. How much of the 24 ms that the compositor spends outside the plug-in is caused by what
   the plug-in answers? The capability switch, measured with the trace, answers it.
