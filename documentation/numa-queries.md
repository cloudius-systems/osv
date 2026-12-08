# NUMA queries

OSv discovers the NUMA topology (core/numa.cc) but does not place memory or
schedule threads by node.  These system calls report that topology:

- `getcpu` returns the current CPU and its node.  A CPU the firmware does not
  place in a node is reported in node 0.
- `numa::node_of_phys()` returns the node of a physical address, from the
  firmware's memory ranges, or -1.

## get_mempolicy

- Flags 0: MPOL_DEFAULT and an empty mask.
- MPOL_F_MEMS_ALLOWED: the nodes that have memory, as the firmware reports them
  (node 0 without NUMA topology).  If the firmware reports nodes but no memory
  ranges, EOPNOTSUPP.  `addr` is ignored, as on Linux.
- MPOL_F_ADDR, with or without MPOL_F_NODE: on one node, MPOL_DEFAULT, or node 0
  with MPOL_F_NODE, as one-node Linux returns, without looking at `addr`.  On two
  or more nodes, EOPNOTSUPP: OSv cannot find the node of an address.
- MPOL_F_NODE without MPOL_F_ADDR: EINVAL, as on Linux under the default policy.
- Unknown flags, MPOL_F_MEMS_ALLOWED with another flag, or a non-null `addr`
  with neither MPOL_F_ADDR nor MPOL_F_MEMS_ALLOWED: EINVAL.

## set_mempolicy

On one node every page is on node 0, so OSv accepts what one-node Linux
accepts: BIND, PREFERRED, INTERLEAVE, PREFERRED_MANY and WEIGHTED_INTERLEAVE
with a mask that names node 0 (or any non-empty mask with RELATIVE_NODES),
PREFERRED with an empty mask, LOCAL, and DEFAULT with an empty mask.  A mask
that names only other nodes, or none where the mode needs one, is EINVAL.  No
policy is kept: `get_mempolicy` still reports MPOL_DEFAULT.

On two or more nodes OSv cannot place memory, so every mode but DEFAULT is
EOPNOTSUPP.

Unknown modes or flags, STATIC_NODES with RELATIVE_NODES, and NUMA_BALANCING
with a mode other than BIND or PREFERRED_MANY are EINVAL.

## Node masks

As on Linux, a mask has `maxnode - 1` bits, and `get_mempolicy` writes
`ALIGN(maxnode - 1, 64) / 8` bytes; libnuma passes the mask size plus one.

| Non-null mask, maxnode | get_mempolicy | set_mempolicy |
| --- | --- | --- |
| 0 | EINVAL | EINVAL |
| 1 | writes no bytes | reads no bits |
| 65 | writes 8 bytes | reads 64 bits |
| 66 | writes 16 bytes | reads 65 bits |

`get_mempolicy` needs `maxnode` at least the number of nodes, and clears every
word it writes.  A null mask ignores `maxnode`; with a non-null mask, `maxnode`
above 32769 (4096 bytes of mask) is EINVAL, checked before any arithmetic.  A
call that fails writes nothing.

`set_mempolicy` ignores the bits past `maxnode - 1` in the last word it reads.
Linux does the same up to its MAX_NUMNODES, but past it rejects any set bit in
the rest of the word.  `set_mempolicy(MPOL_DEFAULT)` on Debian's 6.12.111
x86_64 kernel (MAX_NUMNODES 1024, one node), with one bit set in word 16 of the
mask:

| maxnode | bit in word 16 | Linux | OSv |
| --- | --- | --- | --- |
| 1025 | 0, 1, 63 | success | success |
| 1026 | 0 | EINVAL | EINVAL |
| 1026 | 1, 63 | EINVAL | success |
| 1089, 1090 | 0, 1, 63 | EINVAL | EINVAL |

The masks and the policy are copied with memcpy(), so unaligned buffers work.
As in OSv's other system calls, a bad pointer faults instead of returning
EFAULT.

## Sources and tests

- Linux v6.12 `mm/mempolicy.c` (adc218676eef): kernel_get_mempolicy(),
  do_get_mempolicy(), mpol_new(), get_nodes(), sanitize_mpol_flags().
- numactl v2.0.19 `libnuma.c` (3bc85e37d5a3): the mask size plus one.
- man-pages 5.13 get_mempolicy(2) and set_mempolicy(2).

`python3 tests/tst-numa-queries.py` builds the system call code from linux.cc
and core/numa.cc on the host, with ASan and UBSan, and runs it against topology
fixtures.  `tst-numa-mempolicy.so` makes the system calls in a guest, and
`tests/tst-numa-parser.py` checks the topology discovery.
