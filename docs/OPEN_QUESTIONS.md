# Open Language Questions

Points where the Cpp2 documentation is unclear or silent, found by porting Cpp1
material by hand (`tests/ports/`). Until one is settled, cppfrontier's current
behavior stands. Settled questions are stated in [LANGUAGE.md](LANGUAGE.md)
and `UPSTREAM_AUDIT.md`.

## Documentation discrepancies (recorded in UPSTREAM_AUDIT.md)

- `pb as *D` is documented as `dynamic_cast<D*>(pb)`, but cpp2util rejects it;
  `p* as D` works.
- The contract handler type is documented as `* (* const char)`, but cpp2util's
  handler also takes a `std::source_location`.
