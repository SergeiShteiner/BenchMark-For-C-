# BuildScope

BuildScope is a C++20 command-line tool for measuring the runtime and resource usage of Windows programs. It launches an executable, streams its stdout and stderr, and prints a summary when the process exits. It can monitor numerical solvers and other compute workloads without changes to their source code.

## Features

- Launch executables with Unicode paths and arguments, including spaces.
- Stream stdout and stderr separately as output arrives.
- Show elapsed time, CPU usage, memory working set, and I/O rates live.
- Report the PID, TID, exit code, execution time, and resource counters.
- Press **Q** in an interactive console to force the process to stop. Its output files may be incomplete after a forced stop.

## Build

BuildScope has been tested on Windows x64 with MSYS2 UCRT64 and GCC 14.2.0. The build uses the Windows API and the C++ standard library. Make sure PowerShell can find `g++` on your `PATH`.

Run these commands from the repository root.

```powershell
New-Item -ItemType Directory -Force build | Out-Null
$buildScopeFlags = @('-std=c++20', '-Wall', '-Wextra', '-Wpedantic', '-Werror', '-O2', '-g')

g++ @buildScopeFlags -municode src/main.cpp src/runtime/ProcessRunner.cpp src/runtime/ProcessMonitor.cpp -o build/BuildScope.exe
g++ @buildScopeFlags -municode examples/test_process.cpp -o "build/test child.exe"
```

## Quick start

The mixed workload performs calculations, allocates memory, and writes and reads a temporary file.

```powershell
.\build\BuildScope.exe ".\build\test child.exe" --mixed
```

To exercise individual resources, replace `--mixed` with `--cpu-single`, `--cpu-multi 4`, `--memory 64`, or `--io 24`. Pass `10` to print ten steps at one-second intervals and try stopping the process with **Q**.

To monitor your own program, pass the path to its executable followed by any arguments.

```powershell
.\build\BuildScope.exe .\solver.exe
```

The child process runs in the directory containing its executable. In this example, a solver that opens `bodies.txt` by name will look for it next to `solver.exe`. If the solver takes an input file as an argument, append `.\bodies.txt` to the command. The child's standard input is connected to `NUL`.

## Reading the report

| Metric | What it measures |
| --- | --- |
| `Execution time` | Wall-clock time from calling the process creation API to detecting process exit. |
| CPU | Time spent in user and kernel mode. On the `core` scale, 100% is one logical processor's capacity. On the `total` scale, 100% is the combined capacity of all active logical processors. |
| Memory | Last live working set and private commit, peak working set reported by Windows, highest sampled private commit, and page faults. |
| I/O | Bytes and operations counted by Windows across files, pipes, and devices. Average rates cover the full run. |

Metrics cover the process BuildScope launches directly. Measuring computation and file output separately requires timers inside the monitored program. If a metric is unavailable, the report shows `N/A` or labels the last successful sample.

## Tests

Run the following commands in the same PowerShell session after building. The space in `test child.exe` lets the tests check argument quoting for executable paths.

```powershell
g++ @buildScopeFlags examples/test_pipe.cpp -o build/test_pipe.exe
g++ @buildScopeFlags -municode tests/process_runner_tests.cpp src/runtime/ProcessRunner.cpp src/runtime/ProcessMonitor.cpp -o build/process_runner_tests.exe
g++ @buildScopeFlags -municode tests/process_monitor_tests.cpp src/runtime/ProcessRunner.cpp src/runtime/ProcessMonitor.cpp '-Wl,--wrap=K32GetProcessMemoryInfo' -o build/process_monitor_tests.exe

.\build\test_pipe.exe
.\build\process_runner_tests.exe ".\build\test child.exe" .\build\BuildScope.exe
.\build\process_monitor_tests.exe ".\build\test child.exe"
```

## Project layout

- [src/main.cpp](src/main.cpp) — command-line interface.
- [src/runtime](src/runtime) — process launch, lifecycle control, stream capture, and resource monitoring.
- [src/utils/UniqueHandle.hpp](src/utils/UniqueHandle.hpp) — RAII wrapper for Windows handles.
- [examples](examples) — IPC examples and test workloads.
- [tests](tests) — automated checks T01–T48.
