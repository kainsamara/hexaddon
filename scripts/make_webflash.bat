@echo off
chcp 65001 >nul
setlocal EnableDelayedExpansion
rem ================================================================
rem  HEXADDON - сборка раздельных файлов для веб-прошивальщика WebUSB
rem  Результат: dist\hexaddon-<версия>\
rem
rem  NVS (0x9000-0xE000, Wi-Fi и настройки) в набор НЕ входит,
rem  поэтому при прошивке настройки не затираются.
rem
rem  Запуск: из терминала VSCode (там есть pio) или двойным кликом
rem  по файлу в проводнике.
rem ================================================================
cd /d "%~dp0.."

rem --- выбираем pio: сначала из PATH, потом penv PlatformIO ---
set "PIO=pio"
where pio >nul 2>&1
if errorlevel 1 (
  set "PIO=%USERPROFILE%\.platformio\penv\Scripts\pio.exe"
  if not exist "!PIO!" (
    echo [FAIL] Не найден pio. Запусти скрипт из терминала VSCode
    echo        либо установи PlatformIO Core.
    goto :fail
  )
)

rem --- та же проверка data\index.html, что и в CI: страница должна
rem     парситься, а каждый $('id') в скриптах - существовать в разметке.
rem     Python: сначала из penv PlatformIO (он есть везде, где есть pio),
rem     иначе любой на PATH, который РЕАЛЬНО запускается (в Windows есть
rem     магазинная заглушка python.exe, отвечающая на `where python`).
rem     Везде call: без него .cmd-шим вместо python.exe забрал бы управление
rem     навсегда, и до сборки дело бы не дошло.
rem     Нет Python или JS-парсера - предупреждение; жёсткий гейт - в CI. ---
set "PY="
if exist "%USERPROFILE%\.platformio\penv\Scripts\python.exe" set "PY=%USERPROFILE%\.platformio\penv\Scripts\python.exe"
if not defined PY (
  call python -c "import sys" >nul 2>&1 && set "PY=python"
)
if defined PY (
  echo [0/2] Проверка веб-интерфейса...
  call "!PY!" scripts\check_ui.py data\index.html
  if errorlevel 2 (
    echo [WARN] Нет JS-парсера - нужен node или "pip install esprima" в этот Python; проверка data\index.html пропущена ^(в CI она обязательна^).
  ) else if errorlevel 1 goto :fail
) else (
  echo [WARN] Python не найден - проверка data\index.html пропущена ^(в CI она обязательна^).
)

echo [1/2] Сборка прошивки (веб-интерфейс вшивается автоматически)...
rem --- call обязателен: pio может быть .cmd-шиной (как python выше),
rem     без call она забрала бы управление и до пакета дело не дошло ---
call "!PIO!" run
if errorlevel 1 goto :fail

echo [2/2] Формирование пакета...
rem --- версия из FW_VERSION ---
set "V=unknown"
for /f "tokens=3" %%A in ('findstr /c:"#define FW_VERSION" src\settings.h') do set "V=%%A"
set "V=!V:"=!"

rem --- версия не прочиталась - пакет с именем unknown не собираем ---
if "!V!"=="unknown" (
  echo [FAIL] Не удалось прочитать FW_VERSION из src\settings.h - сборка пакета прервана.
  goto :fail
)
if "!V!"=="" (
  echo [FAIL] Не удалось прочитать FW_VERSION из src\settings.h - сборка пакета прервана.
  goto :fail
)

set "B=.pio\build\esp32c3"
set "OUT=dist\hexaddon-!V!"

if exist "!OUT!" rmdir /s /q "!OUT!"
mkdir "!OUT!"
if errorlevel 1 goto :fail

copy /y "!B!\bootloader.bin" "!OUT!" >nul || goto :fail
copy /y "!B!\partitions.bin" "!OUT!" >nul || goto :fail
copy /y "!B!\firmware.bin"   "!OUT!" >nul || goto :fail

rem --- manifest.json для ESP Web Tools (адреса десятичные) ---
(
echo {
echo   "schemaVersion": 1,
echo   "name": "HEXADDON",
echo   "version": "!V!",
echo   "new_install_prompt_erase": false,
echo   "builds": [
echo     {
echo       "chipFamily": "ESP32-C3",
echo       "parts": [
echo         { "path": "bootloader.bin", "offset": 0 },
echo         { "path": "partitions.bin", "offset": 32768 },
echo         { "path": "firmware.bin", "offset": 65536 }
echo       ]
echo     }
echo   ]
echo }
) > "!OUT!\manifest.json"

echo.
echo Готово: !OUT!
dir /b "!OUT!"
pause
exit /b 0

:fail
echo.
echo [FAIL] Ошибка сборки или копирования.
echo.
pause
exit /b 1
