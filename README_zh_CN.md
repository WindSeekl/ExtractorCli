# ExtractorCli

ExtractorCli 是 GisServerV2 倾斜摄影切片链路使用的原生 OSGB 提取桥。它读取
Smart3D/ContextCapture OSGB 节点，并通过单次命令或常驻 NDJSON Worker 提供
Full + Proxy 生成和 Proxy 逐层合并能力。

## 环境要求

- Windows、MSVC，支持 C++17
- CMake、Ninja
- `vcpkg.json` 声明的依赖

使用项目本地 manifest 安装依赖：

```powershell
vcpkg install --triplet x64-windows
```

配置并构建：

```powershell
cmake -S . -B build -G Ninja `
  -DCMAKE_TOOLCHAIN_FILE="$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" `
  -DVCPKG_BASE="$PWD/vcpkg_installed/x64-windows"
cmake --build build --target ExtractorCli
```

构建过程会把 OSG 插件、vcpkg 运行库、GDAL 数据和 PROJ 数据复制到
`ExtractorCli.exe` 同目录。

## Worker 协议

启动常驻 Worker：

```powershell
ExtractorCli.exe --worker
```

标准输入每行传入一个紧凑 JSON 对象。主要请求类型：

- `extract-group`：读取 OSGB，生成 Full B3DM/mesh 和 Proxy 数据。
- `merge-proxy`：把多个子 Proxy 合并为父 Proxy。

响应会保留请求 `id`，并返回状态、三角形数量和可用的 geometric error 元数据。

## 测试

构建完成后执行协议校验：

```powershell
powershell -File tests/extractor_worker_protocol_test.ps1 `
  -ExtractorCli build/ExtractorCli.exe
```

## 许可证

仓库保留原项目的 `LICENSE`。
