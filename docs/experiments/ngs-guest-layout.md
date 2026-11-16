# Experimental NGS guest/native storage split

This branch preserves a bounded experimental NGS candidate on upstream
`7b28a85e66a7b84c1e19172996841ac3d74d0015`. It is not a gameplay-validated
RubyParty application or a claim of firmware-exact layout compatibility.

Native Rack/Voice/Patch objects and their existing pool layout remain in separate
backing. In the existing private-Rack mode, query and initialization share a
checked guest parameter layout: one active copy packed on 4-byte boundaries,
with a minimum 16-byte, 16-byte-rounded caller requirement. These sizes are an
explicit emulator policy, not recovered firmware metadata. The original mode
keeps its existing query and placement path.

Caller capacity and native backing size are tracked separately. Initialization
finishes fallible construction, range checks and publication reservation before
transferring initial parameter bytes and rebinding parameter pointers. Caller
padding is preserved and failed pre-commit initialization leaves caller bytes
unchanged. Known live System/caller/private-backing overlaps are rejected. The
existing private handles and callback/reclamation structure remain in use.

## Recorded local validation

On macOS arm64, 23 runtime translation units consuming the changed headers were
recompiled and linked with pinned previously built dependencies and other objects.
This was not a new full application build.

- Core storage/lifetime fixtures: 28/28 passed.
- Actual HLE and synthetic ARM/Thumb callback fixtures: 19/19 passed.
- Separate address/parameter API diagnostics: 8/8 passed.

The 288 core definition combinations and 144 public query/init combinations are
subcases, not additional unique tests. The fixed-arena regression chains five
Rack callers using newly queried lengths, writes all active parameter spans and
checks the native System, wrapper, guest-object sentinel and routing queue scan.
The model uses 21,344 guest bytes and 69,596 private native bytes. Preset/state
copy checks use synthetic input and seeded state, not audible DSP output.

`VITA3K_NGS_STORAGE_TESTS=ON` enables the core and API CMake targets. The exact
additional eight-case diagnostic source is archived as
`vita3k/ngs/tests/rack_address_contract_tests.cpp`; it includes the shared API
fixture and was compiled separately in the recorded local harness. It is not an
additional CMake/CTest target in this snapshot, and standard CTest alone should
not be reported as reproducing all 55 local cases. Build this diagnostic instead
of, not together with, the API fixture to avoid duplicate test definitions.

A first allocation-exhaustion test left a 64-KiB tail in the address-space bitmap;
the newly separate 33,648-byte native allocation legitimately fit there. The
fixture was corrected to reserve the entire remaining bitmap. Original failed
results were retained locally, followed by the final passing run.

## Limits

No application/APK was produced or run from this candidate. FVS loading, voices,
saving, thumbnails and restart behavior remain unverified. Android/Windows/Linux,
4-KiB hosts, sanitizers, performance and long sessions were not validated here.
Exact firmware query sizes/layout and acceptance of relocated private handles
remain open compatibility questions. These tests do not cover every import
bridge ABI or concurrent NGS API contract.

AAC/SBR codec modifications, renderer/readback changes, private runtime fault
instrumentation, game files, firmware, keys and saves are not part of this
branch's change relative to the pinned upstream base. No upstream PR is opened
by preserving this branch.
