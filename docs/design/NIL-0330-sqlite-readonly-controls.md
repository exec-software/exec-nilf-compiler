# NIL-0330 · Verify and report each SQLite read-only control

**Status** Implemented in the shared provider. Apple Silicon validation pending.

## Problem

The Apple Silicon runtime and language tests failed at the first
read-only open. The C++ test discarded the provider error and both
language fixtures unwrapped the failed result. The provider also reused
the output from disabling extension loading when checking trusted schema.
A client that returned success without writing the second value could
therefore appear to confirm both settings.

## Decision

Require a fresh zero from each configuration call. Report the operation
that failed with a fixed message and close the connection before exposing
a handle. Preserve the canonical-file, no-follow, private-cache and
read-only requirements, query-only readback, authorizer and statement
restrictions from NIL-0053. Keep both configuration controls mandatory
even when a system library advertises a particular build option.

Report the provider message from the C++, Ny and Matrix fixtures. Test a
missing database through both languages and check that it remains absent
and that the error omits its name.

## Tradeoffs

An incomplete provider can still serve the ordinary SQLite driver.
The read-only driver refuses a connection whenever it cannot confirm a
required control. A stage name distinguishes setup failures without
including the path, SQL, bound values or provider-supplied messages.

## Verification

In a testing-enabled framework build, run

```sh
ctest --test-dir build -R '^nil\.database-(runtime|readonly)$' --output-on-failure
```

Require both tests to pass on a host offering this driver. The runtime
test checks rejected writes, preserved bytes and timestamps, transactions
and subsequent reads. To check failure reporting in an isolated provider
fixture, suppress the trusted-schema output while returning success.
The open must fail at trusted schema even when extension loading has
already returned zero. A build with extension loading compiled out must
still confirm the required controls or refuse the connection.
