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
