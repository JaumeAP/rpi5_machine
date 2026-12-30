# Deferred findings

Low findings of the reviews that were left for later, one per line.

- `scripts/qemu-tree`: once `qemu/` has moved with the patched files carried over, `apply` forgets every record and re-derives each patch alone (`follow_head`), so it stops at a patch whose lines a later one changed ("does not apply"), where `status` says "applied"; keep the records that `carried` accepts. `make unapply` before the move, as documented, avoids it.
