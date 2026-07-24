# Contributing

## Local checks

Run all required checks before submitting a change:

```bash
./scripts/verify.sh
./scripts/coverage.sh
```

New behavior should start with a failing test. Public APIs return `0` on success
and a positive errno value on failure unless the function is explicitly a query.
Keep ownership, timeout, partial-progress, shutdown, and overflow behavior
documented and tested.

Use focused commits and avoid mixing formatting-only changes with behavior
changes.
