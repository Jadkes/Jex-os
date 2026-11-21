# AVOIDED-001 — LFB mapped on a 4 MB PDE boundary

Status: AVOIDED
First seen: phase 0 design
Commit: `d956572` / documented in `docs/gfx.md`
Severity: latent page-table corruption
Subsystem: paging / graphics

## Symptom

No user-visible failure yet. This was found while choosing the virtual
address for the linear framebuffer.

## Evidence

`get_table_in()` self-maps PTE[0] of every new page table for its scratch
window. Mapping a large object at a PDE base would occupy that same PTE[0].

## Root cause (latent)

A 4 MB-aligned virtual address such as `0xF0000000` puts the first LFB page
in PTE[0]. Later non-current page-table access through the recursive map
would corrupt or be corrupted by the LFB mapping.

## Mitigation

Use `GFX_VADDR_BASE = 0xF0001000`: same 4 MB region, but one page in. The
observed mapping is 300 pages at `0xF0001000`.

## Verification

`make test-gfx` and `make gfx-shot` exercise mapping and drawing. `make
run-test` proves the normal paging paths still work.

## Prevention

When mapping MMIO into a recursively managed page table, check which PTE the
recursive window reserves. Do not place long-lived mappings at PTE[0].

## Search tags

`LFB` `PTE0` `self-map` `4MB` `paging` `recursive map` `MMIO`

## Related

- `docs/gfx.md` — "Hardware handoff"
