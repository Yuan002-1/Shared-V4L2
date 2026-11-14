# Porting to another kernel or driver

The package targets Ubuntu `6.8.0-138-generic` using an imported Ubuntu HWE 6.8 media-source subset. Other kernels need a port; changing the build script's release check alone is not enough.

Start from the exact distribution source and configuration for the new running kernel. Record the package version, source commit, local modifications, and target release separately. Keep native source under a new `kernel/ports/<target>/` directory and make the supported target explicit in build and load checks.

Review these boundaries against the target's native code:

1. **V4L2 registration and file lifetime.** Attach and detach at device registration/release, preserve original file/ioctl operations, and handle failure and disconnect paths.
2. **videobuf2 completion.** Preserve ordering among completion stamps, done-list insertion, adapter completion handling, and waiter notification. Review callback lifetime and synchronization with unload.
3. **Queue cancellation.** Keep explicit cancellation scope around native queue teardown; do not infer it from a streaming flag or buffer state.
4. **Driver queue ownership.** Bind the actual capture queue. Review UVC buffer memory assumptions and the nonblocking driver operations used for source recycling, including lock ownership during stream stop.
5. **Memory mapping.** Recheck VMA lifetime, page insertion/remapping, buffer reference counts, private-history allocation, and memory-cgroup accounting APIs.
6. **Build contracts.** Review structure layouts, exported symbols, trace definitions, configuration-dependent objects, module versions, and signing requirements against the installed headers and native source.

The patches in [`kernel/sharedv4l2/integration/`](../kernel/sharedv4l2/integration/) document the UVC integration changes for this source snapshot. Review each hunk against the new source. The adapter's device-eligibility checks are generic; a new driver still needs its own integration.

Validate in stages: compile and inspect the full replacement module set; run the offline core checks; verify module load and restoration; then test real capture, concurrent clients, negotiation, buffer reuse, close/stream-stop, and disconnect on the intended hardware. Record the tested kernel, device, mode, and configuration.
