# ExtractorCli

ExtractorCli is the native OSGB extraction bridge used by GisServerV2. It reads
Smart3D/ContextCapture OSGB nodes and exposes one-shot and persistent NDJSON
worker modes for Full + Proxy generation and proxy merging.

## Requirements

- Windows and MSVC with C++17 support
- CMake and Ninja
- vcpkg dependencies declared in `vcpkg.json`

Install dependencies into the project-local manifest directory:

```powershell
vcpkg install --triplet x64-windows
```

Configure and build:

```powershell
cmake -S . -B build -G Ninja `
  -DCMAKE_TOOLCHAIN_FILE="$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" `
  -DVCPKG_BASE="$PWD/vcpkg_installed/x64-windows"
cmake --build build --target ExtractorCli
```

The build copies the OSG plugins, vcpkg runtime DLLs, GDAL data, and PROJ data
next to `ExtractorCli.exe`.

## Worker Protocol

Start a persistent worker:

```powershell
ExtractorCli.exe --worker
```

Send one compact JSON object per line. Supported request types include:

- `extract-group`: decode OSGB inputs and write Full B3DM/mesh plus Proxy data.
- `merge-proxy`: merge child Proxy files into a parent Proxy file.

Each response preserves the request `id` and reports `status`, triangle counts,
and geometric error metadata when available.

## Test

After building, run the protocol validation:

```powershell
powershell -File tests/extractor_worker_protocol_test.ps1 `
  -ExtractorCli build/ExtractorCli.exe
```

## License

This repository retains the original project license in `LICENSE`.
