## Summary

<!-- What changed and why. Plain prose, in English. -->

## Evidence

<!-- State the evidence level honestly (E0–E4, docs/architecture/CONFORMANCE.md):
     what ran, on which lane, with what result. Say what is NOT verified. -->

## Upstream intake

<!-- If this change imports, copies, updates or repins any upstream code, dependency
     or external binary, the same change must update docs/architecture/upstream-intake.json
     (the entry's pin, licence, credit, repro, applicability, risks, tests and owner).
     Otherwise write "no upstream intake change". -->

## Process-identity branches

<!-- If this change adds control flow selected by executable or process identity,
     the same change must register the exception in tests/policy/process_identity.json.
     Otherwise write "none". -->

## Test plan

- [ ] `python3 tools/rn_catalogue.py validate`
- [ ] `make test` (or the host lane)
- [ ] targeted catalogue cases for the touched area
