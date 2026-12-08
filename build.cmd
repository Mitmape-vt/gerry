@echo off
setlocal
pushd "%~dp0"
set "GERRY_COMPILER=clang"
where clang >nul 2>nul
if errorlevel 1 set "GERRY_COMPILER=C:\Program Files\LLVM\bin\clang.exe"
if not exist build mkdir build
"%GERRY_COMPILER%" -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror calendar_driver.c schedule_gen.c sequential_scheduler.c parallel_scheduler.c reservation_calendar.c federation_events.c optimized_scheduler.c gerry_iterative.c gerry_driver.c gerry_platform.c task_generation.c reference_runtime/iterativeRepair.c reference_runtime/manageSchedule.c reference_runtime/manageCircularBuffer.c -o build\gerry.exe
if errorlevel 1 goto failed
"%GERRY_COMPILER%" -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror -DGERRY_DEFAULT_SEQUENTIAL calendar_driver.c schedule_gen.c sequential_scheduler.c parallel_scheduler.c reservation_calendar.c federation_events.c optimized_scheduler.c gerry_iterative.c gerry_driver.c gerry_platform.c task_generation.c reference_runtime/iterativeRepair.c reference_runtime/manageSchedule.c reference_runtime/manageCircularBuffer.c -o build\gerry_sequential.exe
if errorlevel 1 goto failed
echo Built build\gerry.exe and build\gerry_sequential.exe
popd
exit /b 0
:failed
popd
exit /b 2
