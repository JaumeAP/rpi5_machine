# Deferred findings

Low findings of the reviews that were left for later, one per line.

- `scripts/qemu-tree`: once `qemu/` has moved with the patched files carried over, `apply` forgets every record and re-derives each patch alone (`follow_head`), so it stops at a patch whose lines a later one changed ("does not apply"), where `status` says "applied"; keep the records that `carried` accepts. `make unapply` before the move, as documented, avoids it.
- `overlay/hw/audio/designware_i2s.c`: a voice that fails to open is not tried again at the same rate until another has been used or QEMU restarts, not even after a reset; clear `out_rate` and `in_rate` of a voice that is NULL when its channel stops.
- `overlay/hw/audio/designware_i2s.c`: a guest that alternates between two rates of `clk_i2s` while it records from a backend that cannot still has each failure reported.
- `overlay/hw/audio/designware_i2s.c`: the transmit and receive halves mirror each other; index the paired state by direction.
- `overlay/hw/dma/dw_axi_dmac.c`: the comment on `dw_axi_dmac_step()` holds for the accesses to the data only, not for those to the list, after which "enabled" is not looked at. That disabling a channel ends its suspension lacks its "Unverified (PLAN.md P41)".
- `overlay/tests/qtest/rp1-dma-test.c`: the ring of `test_dma_endless` ends after its long block, so the test covers that block only; have two items make each other valid. The include of `qobject/qdict.h` is unused.
- `overlay/tests/qtest/raspi5b-test.c`: thirteen tests write out the sequence that `migrate()` of `raspi5b-test-util.h` has.
- `tests/fuzz/seeds.py`: the list of `dma()` never reaches its second item, as an odd count of reads keeps the two patterns in step; make it 12.
