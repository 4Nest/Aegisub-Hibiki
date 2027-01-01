# Hibiki Vendored Lightweight Third-Party Dependencies (M0)

All libraries below are permissively licensed, self-contained C/C++ sources compiled statically with the root dynamic CRT (`/MD`), introducing zero external runtime DLLs.

| Library | Version / Pinned Commit | License | Path | Purpose |
| --- | --- | --- | --- | --- |
| `nlohmann/json` | `v3.12.0` | MIT | `nlohmann/json.hpp` | MCP JSON-RPC 2.0 & Hibiki Bridge v1 serialization |
| `yhirose/cpp-httplib` | `v0.73.0` | MIT | `httplib/httplib.h` | Localhost `127.0.0.1` Streamable HTTP / SSE server |
| `Signalsmith-Audio/signalsmith-stretch` | `88061fd4eda56a2353c5d65c74aa3f4ccf76f9da` | MIT | `signalsmith-stretch/` | Pitch-preserving audio time-stretch (`0.5x ~ 2.0x`) |
| `Signalsmith-Audio/linear` | `7bb1c8f36794d6980080ce817c91f8da8fe56a66` | MIT | `signalsmith-linear/` | STFT / Linear DSP support for Signalsmith Stretch |
| `surge-synthesizer/pffft` (Julien Pommier) | `d027f2a290ca0047d95513c2a20570d13557e381` | BSD-like | `pffft/` | SIMD Real/Complex FFT for high-FPS audio spectrogram |
