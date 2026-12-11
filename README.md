# Composite Input vcomponent

This repository folder contains Composite Input component service that is expected to consume the RDK HALIF Composite Input AIDL interfaces.

## Table of Contents

- [Composite Input (vDevice) README](#composite-input-vcomponent)
  - [Acronyms, Terms and Abbreviations](#acronyms-terms-and-abbreviations)
  - [Build linux binder for Target Linux](#build-linux-binder-for-target-linux)
  - [Build RDKCompositeInputService](#build-rdkcompositeinputservice)
  - [Run Composite Input](#run-rdkcompositeinputservice)
  - [IPC profile preparation](#ipc-profile-preparation)

## Acronyms, Terms and Abbreviations

| Acronym / Term | Description |
|----------------|-------------|
| **AIDL** | Android Interface Definition Language |
| **HAL** | Hardware Abstraction Layer |
| **HFP** | HAL Feature Profile (YAML profile used to configure the vComponent) |
| **RDK** | Reference Design Kit |
| **UT-Core** | RDK Unified Test Core Framework |
| **UT ControlPlane** | UT-Core / UT-Control control plane for receiving YAML/KVP control messages |
| **VTS** | Vendor Test Suite |
| **YAML** | Yet Another Markup Language (configuration format) |

## Build RDKCompositeInputService

### Prerequisites for UT-Core

This module relies on UT-Core / UT-Control headers and libraries. Please ensure all required packages for UT-Core are installed. See:  
[Packages for ut-core](https://github.com/rdkcentral/ut-core/wiki/UT-Core-Building-using-Docker-or-Vagrant#script-for-installing-basic-packages-for-ut-core)

### Clone the Repository

```bash
git clone git@github.com:rdkcentral/rdk-halif-aidl-vcomponent-compositeinput.git

cd rdk-halif-aidl-vcomponent-compositeinput
```

### Environment variables

The build is driven by `./build.sh` in this repository. It uses (or defaults) the following environment variables:

- `UT_CORE_VERSION`: Specific version of UT-Core to build. If not set, the script checks out the latest tag.
- `RDK_HALIF_AIDL_VERSION`: Git ref used if the script must clone `rdk-halif-aidl`. The script defaults to `main`.

Example:

```bash
export UT_CORE_VERSION=5.1.0
export RDK_HALIF_AIDL_VERSION=0.23.0
```

### Build command (Target Linux)

From the repository root:

```bash
./build.sh Target=linux
```

At a high level, the `build.sh` script:

1. Stages Linux binder service-manager binaries, headers, and libraries into `build/usr`.
2. Generates AIDL C++ headers for the `RDKCompositeInput` interface (AIDL “current”).
3. Builds the AIDL support library via `aidl_lib/Makefile`.
4. Clones and builds `ut-core` (checked out to `UT_CORE_VERSION`) and stages required headers.
5. Builds the RDKCompositeInput service using CMake. The service executable is named `RDKCompositeInputService`.

## Run RDKComposite InputService

### Run the service on a target device

To run the RDKCompositeInput Binder service:

1. Copy the repository’s `build/` folder onto the target device (for example using `scp`), or otherwise ensure the built binary and `vcomponent_configurations/` directory are present on the target filesystem.
2. Run the RDKCompositeInput service binary.

The service executable is named:

- `RDKCompositeInputService`

### Command line interface

The RDKCompositeInput service supports the following command line flags:

- `--hfp <path>`: Optional HFP YAML path.  
  Default: `vcomponent_configurations/hfp-compositeinput.yaml`
- `--port <port>`: Optional UT ControlPlane port to listen on.  
  Default: `8086`

Example:

```bash
./RDKCompositeInputService --hfp vcomponent_configurations/hfp-compositeinput.yaml --port 8086
```

If `--help` (or `-h`) is provided, or if an unknown argument is provided, the service prints usage and exits with failure.

## IPC profile preparation

Increments 1–2 provide a separate Composite-owned `ipc/` library, strict
`stream_playback` parsing, asynchronous immutable asset preparation, and paced
I420 video plus optional S16LE PCM publication on Binder controller start.
PlaneControl and AudioMixer integration remain later increments: IPC publication
alone does not establish visible video or audible audio. Existing signal commands
and control-only controller behavior are unchanged. Preparation success is still
reported as `prepared_not_activated`: preparing a profile never starts a controller.

### Library build and installation

The target is `rdk_compositeinput_ipc`, producing
`librdk_compositeinput_ipc.so` (SONAME `librdk_compositeinput_ipc.so.1`).
Neither its standalone build nor the Composite service build depends on the
HDMI source tree or HDMI Binder service.

```bash
cmake -S ipc -B build/ipc-standalone -DCOMPOSITEINPUT_IPC_BUILD_TESTS=ON
cmake --build build/ipc-standalone --parallel 4
ctest --test-dir build/ipc-standalone --output-on-failure
cmake --install build/ipc-standalone --prefix "$PWD/build/ipc-stage"
```

An external CMake consumer uses `find_package(RdkCompositeInputIpc 1 CONFIG REQUIRED)`
and links `RdkCompositeInputIpc::rdk_compositeinput_ipc`. Installed headers live
under `include/compositeinput-ipc/rdk/compositeinput_ipc/` and the C++ API is in
namespace `rdk::compositeinput_ipc`. Header paths and mangled symbols are therefore
distinct from HDMIInput's `librdk_ipc` (`<rdk/ipc/...>`, `rdk::ipc`), so one process
(for example VideoSink PlaneControl) may link both libraries. The exported target
supplies the correct include path. The wire protocol is unchanged and remains
interoperable with `librdk_ipc` peers.

The service parser reads the playback command through the public UT control
`ut_kvp` API only (no libfyaml headers are needed). For an already configured service SDK,
enable both test options:

```bash
cmake -S . -B build -DCOMPOSITEINPUT_BUILD_PLAYBACK_TESTS=ON -DCOMPOSITEINPUT_IPC_BUILD_TESTS=ON
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure
```

### Configuration and command

Set the approved asset root with `COMPOSITEINPUT_AV_ASSET_ROOT`
(default `/run/compositeinput`). For each configured port `<n>`, use complete
`COMPOSITEINPUT_PORT_<n>_VIDEO_SOCKET` / `..._VIDEO_CONSUMER_UID` and optional
`COMPOSITEINPUT_PORT_<n>_PCM_SOCKET` / `..._PCM_CONSUMER_UID` pairs.
An absent pair disables that endpoint; a partial/malformed pair is rejected.
PCM requires video and must use a different socket path. An enabled profile
requires its video endpoint, plus its PCM endpoint when audio is enabled.
There are no HDMI environment fallbacks. Socket directories must be
deployment-owned and non-world-writable before starting producers.
Cross-port/cross-service endpoint uniqueness remains a deployment requirement.

Example preparation command for a known HFP port:

```yaml
compositeinput:
  command: stream_playback
  params:
    schemaVersion: 1
    port: 0
    enabled: true
    mode: raw_loop
    loop: true
    video:
      path: /run/compositeinput/port0.i420
      pixelFormat: I420
      width: 720
      height: 576
      stride: 720
      frameCount: 1
      fpsNumerator: 25
      fpsDenominator: 1
    audio:
      enabled: true
      path: /run/compositeinput/port0.s16le
      sampleFormat: S16LE
      sampleRate: 48000
      channels: 2
      blockFrames: 480
```

Video is tightly packed even-dimension I420, up to 8192 pixels per dimension,
subject to a 64 MiB frame cap. `stride` equals width. Cadence must be positive
and within 1/60 through 240 fps. The video file length must exactly equal the
derived frame size times `frameCount`. These are simulation layout limits,
not a claim that every mode is supported by a deployed sink.

Audio is optional (omit `audio` or use `audio: {enabled: false}`). Enabled audio
requires S16LE, one or two channels, and one of 8000, 11025, 16000, 22050, 24000,
32000, 44100, 48000, 88200, or 96000 samples/second. Blocks must span 10–80 ms,
contain at most 4096 sample frames, and divide the PCM file exactly.
The field is `sampleRate`, not HDMI's historical naming.

Duplicate keys, inapplicable fields (for example video/audio settings in a
disabled profile), decoded control characters, unsupported layouts, and
noncanonical decimal values are rejected. Unknown fields are ignored; YAML
aliases and tags are resolved by `ut_kvp` and treated as their scalar text.
Asset paths must be absolute, local, beneath the approved root, and free of
empty/dot components. Every component is opened without following symlinks,
including the approved root. Special files, empty files, size mismatches, and
files whose metadata changes during loading are rejected.

### Controller lifecycle and publication

1. Configure the service environment and send `stream_playback` for an HFP port.
   Wait for the preparation result before invoking Binder start.
2. Open the port and start its controller. An enabled request without a valid
   prepared snapshot fails back to READY; a failed replacement may still use the
   last good snapshot. Without an enabled request, start remains control-only.
3. Report `connection_status`, `signal_status`, and `video_mode` through the UT
   control plane. Publication requires STARTED, connected, STABLE, and a detected
   progressive mode matching the frozen asset dimensions and cadence (within
   0.01 Hz for the AIDL float representation). No media command fabricates signal.
4. Attach authenticated Composite media consumers to the configured sockets.
   Video uses NativeI420V2; PCM uses the existing S16LE media profile.
   Missing consumers do not prevent Binder start or cause unbounded waits.
5. Stop the controller before closing it. Stop, controller death, and port
   destruction disable publication and retire workers outside the port mutex.

The active run freezes the prepared revision at start. Replacement and disable
commands affect the next start, never hot-swap a running stream. Both workers
share one steady-clock origin, reset on eligibility recovery. Their assets loop
independently; rational video cadence and sample-count PCM pacing do not drift
through repeated integer-duration addition. Missed units are skipped, not
published in a catch-up burst. Initial frames and pacing gaps are discontinuous.

Loss of connection, signal stability, or compatible detected mode invalidates
both streams, even if recovery arrives before a worker observes the loss.
`clear_video_mode` pauses publication without changing signal status or emitting
a synthetic signal callback. Active IPC sessions receive terminal FLUSH on
invalidation; consumers must release frames, clear output, acknowledge FLUSH,
and reconnect for the new generation. Recovery uses one new A/V epoch.

Endpoint binding and worker creation are transactional: failure returns the
port to READY and releases the started-port slot exactly once. IPC handshakes
and I/O use bounded deadlines; retirement pumps FLUSH for up to 250 ms per worker,
with both workers signalled before joining. Unproven remote retirement retains
the IPC layer's process-lifetime source/port/media quarantine; reconnecting cannot
authorize reuse of potentially held buffers. Such a consumer must be quiesced
before coordinating a service restart. Producers log revision, eligibility
changes, failures, and shutdown publication/skip counts.

Tests use real IPC consumers and local Binder listeners, not deployed sink
backends. Run the commands above to cover timing, independent loops,
backpressure, rapid recovery, identity isolation, quarantine, lifecycle
rollback/accounting, immutable active profiles, and deferred/stale client death.

### Ownership and revisions

Each queued request receives a monotonic per-port revision. Asset I/O runs on
a worker outside dispatch and state locks. Only the latest request can publish
a prepared snapshot. Failed asset replacement retains the last good snapshot;
diagnostics include requested and retained revisions. Parser/configuration
rejection does not queue a revision or mutate the existing snapshot.

Disable with the minimal command:

```yaml
compositeinput:
  command: stream_playback
  params: {schemaVersion: 1, port: 0, enabled: false}
```

Disable clears pending/current preparation for subsequent use and supersedes
older work. Previously acquired immutable snapshots remain valid. It does not
stop a controller or change physical/simulated signal status.

Combined retained video/PCM is limited to 160 MiB per prepared profile.
A 384 MiB reservation budget spans preparations and externally held snapshots
within this library's process; a replacement temporarily counts alongside the
old snapshot. Separate HDMI and Composite service processes have separate
budgets. These caps do not include downstream copies/pools or establish an
aggregate system memory budget.
