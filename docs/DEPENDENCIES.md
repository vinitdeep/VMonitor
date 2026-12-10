# Dependencies

No cloud services, no paid APIs, no runtime downloads. Everything below is free to use.

## Windows transmitter (`windows/`)

| Dependency | Version used | Licence | Notes |
|---|---|---|---|
| Windows SDK (WASAPI, MMDevice, AVRT/MMCSS, Winsock 2, qWAVE) | 10.0.22621.0 | Microsoft SDK licence; system DLLs ship with Windows | `ole32`, `avrt`, `ws2_32`, `qwave` |
| MSVC toolset (Visual Studio 2022 Build Tools) | 14.44 | Microsoft; free Build Tools licence | static CRT (`/MT`), so no VC++ redistributable is needed |
| CMake | ≥ 3.20 | BSD-3-Clause | build only |

No third-party libraries. The WAV I/O, chirp correlator and statistics are written in this project.

**ASIO (not used):** the Steinberg ASIO SDK is free to download, but under Steinberg's own licence agreement,
which doesn't allow redistributing the SDK sources. An ASIO backend can be added later by having each
developer download the SDK themselves. It isn't included.

## Android receiver (`android/`)

| Dependency | Version | Licence |
|---|---|---|
| [Oboe](https://github.com/google/oboe) (via Prefab AAR `com.google.oboe:oboe`) | 1.11.2 | Apache-2.0 |
| Android NDK (AAudio, OpenSL ES fallback, liblog) | 27.0.12077973 | Android SDK licence |
| Kotlin / kotlinx (Compose compiler plugin) | 2.2.10 | Apache-2.0 |
| Android Gradle Plugin | 9.1.0 | Apache-2.0 |
| Gradle | 9.3.1 (wrapper) | Apache-2.0 |
| AndroidX Core KTX | 1.15.0 | Apache-2.0 |
| AndroidX Lifecycle runtime | 2.8.7 | Apache-2.0 |
| AndroidX Activity Compose | 1.9.3 | Apache-2.0 |
| Jetpack Compose BOM (UI, Material 3) | 2024.12.01 | Apache-2.0 |
| CMake (SDK package) | 3.22.1 | BSD-3-Clause |

Exact versions: [`android/gradle/libs.versions.toml`](../android/gradle/libs.versions.toml).

Apache-2.0 requires keeping the licence and NOTICE text when you redistribute. Add an "Open-source
licences" screen listing Oboe/AndroidX/Kotlin before a public release.

## Project code

Original code in this repository is released under the [MIT License](../LICENSE). The MIT licence is
compatible with the Apache-2.0 dependencies above; a redistributed APK must still carry their licence
and NOTICE texts.
