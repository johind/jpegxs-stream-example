# Contributing to jpegxs-stream-example

## Scope

Two programs that people read to learn how librtp, libjxsv, and SVT-JPEG-XS fit together. This
repository owns sockets, pacing, packet order, SDP, and the command line. It uses the libraries only
through their public headers and CMake targets.

- When a library gets something wrong, fix it in that library and update its tag in
  `CMakeLists.txt`. To try a local checkout, configure with
  `-DFETCHCONTENT_SOURCE_DIR_LIBJXSV=../libjxsv` or `_LIBRTP`.
- The code is the documentation: one file per program, top to bottom, no layers of its own. A
  comment says why, not what the call does.
- Do not claim a standard the code does not meet. The README's Standards table is the claim.

## Standards

Pinned editions:

- RFC 3550
- RFC 9134
- RFC 8866
- RFC 4570
- ISO/IEC 21122-2:2019, for the level of each format
- SMPTE ST 2110-21:2022, for how fast `jxs-send` makes up lost time. It does not claim compliance

## Tests

- The interoperability tests against GStreamer are the main tests. Expected codestreams come from
  the other side: what GStreamer encoded, or what `jxs-send` encoded, never from the same program
  that checks them.
- Break the code on purpose to see a new test fail before you trust it passing.
- Run the Docker suite after a change to pacing. Sleeps are much coarser there than on a Mac.

## Changes

Use Conventional Commits (`feat(send): …`, `test(interop): …`) on a branch.
