Configure this directory with a native compiler, separately from target builds:

```sh
cmake -S Tests/Hosted -B build/hosted
cmake --build build/hosted --parallel
ctest --test-dir build/hosted --output-on-failure
```

`python3 Tools/build.py hosted` configures, builds, and runs the same project
under `build/hosted/Debug`. It does not compile target images.

KStd and HAL-free driver tests have separate executables; their source files
are in `kernel/KStd/tests` and `drivers/tests`. Use
`ctest --test-dir build/hosted -L kstd` or `-L driver` to select them.
SDK and CRT unit test sources are in `userspace-base/SDK/tests` and
`userspace-base/CRT/tests`; selected kernel and application tests are in
their component directories. SDK tests use the `sdk` label. Separate kernel
and application tests use the `kernel` and `application` labels. Cross-component tests use the
`integration` label where separated. `KernelTests` also contains
cross-component tests.

To build SDK and CRT tests without kernel or application sources, configure
with `-DUNDOS_SDK_TESTS_ONLY=ON`. The full configuration also runs the
application and cross-component tests.

The kernel log latency diagnostic is excluded from the normal test run. Run
it explicitly with:

```sh
build/hosted/tests/KernelTests '[.kernel-log-latency]'
```

Its timing is a host diagnostic, not a target performance guarantee.

Keep warnings-as-errors enabled. Remove stale fixture state instead of
suppressing unused-variable warnings. For `kstd::error_code`, use
`REQUIRE_FALSE(status)` for success and compare specific failures with their
error enums. Zero codes from different categories are all successful, but
are not equal. Graphics fixtures need a valid backing device because adapter
registration subscribes to device events.
