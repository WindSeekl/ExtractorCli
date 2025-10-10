@echo off
rem 设置源路径
set SOURCE_PATH="D:\cddlib\vcpkg\installed\x64-windows\share\proj\proj.db"

rem 设置目标路径
set DEST_PATH="D:\cdd\Cesium3DTilesConverter-master\cmake-build-debug-visual-studio\src\ConvertApp\proj_data\proj.db"

rem 检查源文件是否存在
if not exist %SOURCE_PATH% (
    echo 错误：源文件 %SOURCE_PATH% 不存在！请检查路径。
    pause
    exit /b 1
)

rem 检查目标目录是否存在，如果不存在则创建
if not exist "D:\cdd\Cesium3DTilesConverter-master\cmake-build-debug-visual-studio\src\ConvertApp\proj_data\" (
    echo 目标目录不存在，正在创建...
    mkdir "D:\cdd\Cesium3DTilesConverter-master\cmake-build-debug-visual-studio\src\ConvertApp\proj_data\"
)

rem 执行复制操作
echo 正在复制 %SOURCE_PATH% 到 %DEST_PATH%...
copy /y %SOURCE_PATH% %DEST_PATH%

echo 复制完成。
pause