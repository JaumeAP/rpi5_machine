# Deferred findings

Low findings of the reviews that were left for later, one per line.

- `scripts/qemu-tree`: once `qemu/` has moved with the patched files carried over, `apply` forgets every record and re-derives each patch alone (`follow_head`), so it stops at a patch whose lines a later one changed ("does not apply"), where `status` says "applied"; keep the records that `carried` accepts. `make unapply` before the move, as documented, avoids it.
- `overlay/hw/audio/designware_i2s.c`: a guest that alternates between two rates of `clk_i2s` while it records from a backend that cannot still has each failure reported.
- `overlay/hw/audio/designware_i2s.c`: the transmit and receive halves mirror each other; index the paired state by direction.
- `overlay/hw/dma/dw_axi_dmac.c`: the comment on `dw_axi_dmac_step()` holds for the accesses to the data only, not for those to the list, after which "enabled" is not looked at. That disabling a channel ends its suspension lacks its "Unverified (PLAN.md P41)".
- `overlay/tests/qtest/rp1-dma-test.c`: the ring of `test_dma_endless` ends after its long block, so the test covers that block only; have two items make each other valid. The include of `qobject/qdict.h` is unused.
- `overlay/tests/qtest/raspi5b-test.c`: thirteen tests write out the sequence that `migrate()` of `raspi5b-test-util.h` has.
- `tests/fuzz/seeds.py`: the list of `dma()` never reaches its second item, as an odd count of reads keeps the two patterns in step; make it 12.
- `-seed` on a macOS host: QEMU's main loop runs in a thread that `-seed` does not seed, so the RNG200's data differs from run to run and the qtest `rng/seed` fails there; seed that thread in `qemu/system/main.c`.
- `tests/smoke/test_suite.py`: `test_replay` fails now and then with "Missing random event in the replay log", more often on a busy host. At a reset the main loop reads the device tree's seeds, while the log has first the `CHECKPOINT_CLOCK_WARP_ACCOUNT` that QEMU's vCPU thread wrote before it stopped; in the replay the thread can stop before it gets there. The race is in QEMU's `main_loop_should_exit()` and `rr_cpu_thread_fn()`.
- `patches/0064`: `*res` of `sdhci_adma_whole_blocks()` is set for reads only and carries over between descriptors, and the message still says that reads into memory that does not answer go through the FIFO buffer; set it in the helper, restore upstream's initialiser and correct the message.
- `patches/0063`: the block accounting of `sd_blocks_moved()` could go further into `sd.c`'s byte-wise path.
- `tests/os/run.py`: the prompt is missed when a kernel message or a colour reset comes with it, and the run then waits for all of `--seconds`; drop `\Z` and require the `:` after the host name, and say when there was no prompt. `--help` no longer names the QEMU options, and what SCRIPT needs of the guest is not documented.
- `tests/os/stress.sh`: its Python is written inside the shell script.
- `tests/os/sound.py`: a class for one instance, and another way of choosing the card than `stress.sh`.
- `overlay/tests/qtest/raspi5b-test.c`: the `adma2` loop over 1 and 2 blocks tests one path twice, and the FIFO's error path is untested; pass a length in bytes, one block and 100.
- `scripts/qtest-loop`: each TEST lists every program again; a test that hangs for good blocks its worker and prints nothing; the documented `raspi5b-test -l` needs `QTEST_QEMU_BINARY`.
- `scripts/rpi5-vm`: a SIGHUP or SIGTERM while the card is made leaves the partial file behind; handle both as `rpi5-boot`'s `stop` does.
- `tests/smoke/test_rpi5_vm.py`: nothing tests that `download` uses `HttpsOnly`; answer `https_open` with a redirect to http.
- `scripts/rpi5-vm`: it walks the `-M`/`-machine` pairs as `rpi5-boot`'s `machine_serial` does; share one helper. A user's `-audiodev` with the id `audiodev0` may clash with the added `-audio`. The card is made with mode 0600. The module docstring's sentence on memory and network is badly wrapped.
- `scripts/rpi5-boot`: the SD card's throttle waits inside `sd.c`'s synchronous transfers, with the BQL held, a few ms at a time while the card is busy; pace the SDHCI's completion on its transfer timer instead. The card's operations a second are not held.
- `scripts/rpi5-vm`: no `--sd-speed` to pass to `rpi5-boot`.
- `patches/0076`: no test of its own, and its message does not say that it also exempts virtio-blk's, SCSI's and NVMe's unmapping zero writes. The machine documentation does not say that `rpi5-boot` holds the SD card's speed.
- `tests/qtest/raspi5b-test.c`, `/aarch64/raspi5b/rng/seed`: fails on a macOS host (two runs with `-seed 42` read different words), before and after the Compute Module 5 merge; CI passes on Linux. `make check` stops there on a Mac.
- The SD card's speed lives in `scripts/rpi5-boot`, not in the machine: a plain `-M raspi5b -drive if=sd` runs at the host's speed, and `rpi5-lab`'s exact mode does not time the card. Pacing in the SD model on the virtual clock would give both, and make patch 0076 unnecessary.
- The card's throttle has a fixed burst of a tenth of a second: about 9 MB read or 7.5 MB written after an idle spell go at the host's speed.
- `patches/0076`: virtio-blk, SCSI, NVMe and NBD zero writes with unmap bypass the write limits, also when zeros are really written (`discard=ignore`).
- `.github/workflows/image.yml`: the build step holds the job's write token permission, and each run starts from the last saved build and adds to it, with no size limit (GitHub refuses an asset over 2 GiB). The other CI jobs clone Buildroot, which they do not use.
- `image/linux.config`: no stated origin; `CONFIG_MODVERSIONS=y` with modules off, `CONFIG_CMDLINE` names `ttyAMA0` while `cmdline.txt` uses `ttyAMA10`, and `snd_aloop` is built in and switched off without a reason.
- `docs/agents/issue-tracker.md`: none of the examples carries `GH_REPO`, and a prefix covers one command only; say so, and ask for `gh repo set-default JaumeAP/rpi5_machine` once per clone, or `gh` picks `upstream`.
- `docs/agents/issue-tracker.md`: the list command drops the authors of a public tracker's comments; keep them and say that only the owner's text directs work.
