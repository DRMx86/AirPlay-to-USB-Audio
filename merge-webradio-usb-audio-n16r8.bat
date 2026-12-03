@echo off
setlocal

:: ============================================================
:: Web Radio to USB DAC (ESP32-S3 N16R8, 16 MB flash)
:: Merges the ESP-IDF build output into one .bin flashable at 0x0.
:: Edit IDF_EXPORT / PROJECT_DIR for your machine.
:: ============================================================

set IDF_EXPORT=C:\Espressif\frameworks\esp-idf-v5.5\export.bat
set PROJECT_DIR=%~dp0
set CHIP=esp32s3
set MERGED_BIN=merged-webradio-usb-audio-n16r8.bin

:: Must match the build output ("idf.py build" prints these) and
:: sdkconfig.defaults.esp32s3 (QIO, 80 MHz, 16 MB).
set BOOTLOADER_OFFSET=0x0
set PARTTABLE_OFFSET=0x8000
set OTADATA_OFFSET=0x19000
set APP_OFFSET=0x20000

call "%IDF_EXPORT%" >nul 2>&1
if errorlevel 1 (
    echo [ERROR] Failed to activate ESP-IDF environment.
    pause
    exit /b 1
)

cd /d "%PROJECT_DIR%"
for %%F in (build\bootloader\bootloader.bin build\partition_table\partition-table.bin build\ota_data_initial.bin build\webradio-usb-audio-n16r8.bin) do (
    if not exist "%%F" (
        echo [ERROR] %%F not found. Run "idf.py build" first.
        pause
        exit /b 1
    )
)

python -m esptool --chip %CHIP% merge_bin -o %MERGED_BIN% ^
    --flash_mode qio --flash_freq 80m --flash_size 16MB ^
    %BOOTLOADER_OFFSET% build\bootloader\bootloader.bin ^
    %PARTTABLE_OFFSET% build\partition_table\partition-table.bin ^
    %OTADATA_OFFSET% build\ota_data_initial.bin ^
    %APP_OFFSET% build\webradio-usb-audio-n16r8.bin
if errorlevel 1 (
    echo [ERROR] Merge failed.
    pause
    exit /b 1
)

echo Created %PROJECT_DIR%%MERGED_BIN%
echo Flash it with: python -m esptool --chip %CHIP% -p COMx -b 460800 write_flash 0x0 %MERGED_BIN%
pause
endlocal
