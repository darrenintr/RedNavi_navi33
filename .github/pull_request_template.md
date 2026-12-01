## Summary

<!-- What changed and why. Plain prose, in English. -->

## Evidence

<!-- Use the highest evidence level and its corresponding lane. Add any other
     test commands and their outcomes under Tests and Results. For E0, describe
     the source review and why tests were not run. Use "None" for Gaps only
     when all relevant behavior was verified.
     For E3/E4, also add "- Bench: ..." with the machine/GPU and
     "- Artifact SHA-256: ..." with the tested build digest. -->

- Level:
- Lane:
- Revision:
- Tests:
- Results:
- Gaps:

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
