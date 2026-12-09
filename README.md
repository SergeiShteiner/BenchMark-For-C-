# BuildScope

BuildScope is a C++20 command-line tool for measuring GCC builds and the runtime and resource usage of Windows programs. It can time individual compilation steps and linking, or launch an executable, stream its output, and report its resource usage.

## Features

- Launch executables with Unicode paths and arguments, including spaces.
- Stream stdout and stderr separately as output arrives.
- Show elapsed time, CPU usage, memory working set, and I/O rates live.
- Report the PID, TID, exit code, execution time, and resource counters.
- Build multiple C++ source files with GCC and report the time per file, linking time, and total build time.
- Press **Q** in an interactive console to force the process to stop. Its output files may be incomplete after a forced stop.

## Build

BuildScope has been tested on Windows x64 with MSYS2 UCRT64 and GCC 14.2.0. The build uses the Windows API and the C++ standard library. Make sure PowerShell can find `g++` on your `PATH`.

Run these commands from the repository root.

```powershell
New-Item -ItemType Directory -Force build | Out-Null
$buildScopeFlags = @('-std=c++20', '-Wall', '-Wextra', '-Wpedantic', '-Werror', '-O2', '-g')

g++ @buildScopeFlags -municode src/main.cpp src/build/GccCompiler.cpp src/runtime/ProcessRunner.cpp src/runtime/ProcessMonitor.cpp -o build/BuildScope.exe
g++ @buildScopeFlags -municode examples/test_process.cpp -o "build/test child.exe"
```

## Quick start

The mixed workload performs calculations, allocates memory, and writes and reads a temporary file.

```powershell
.\build\BuildScope.exe run ".\build\test child.exe" --mixed
```

To exercise individual resources, replace `--mixed` with `--cpu-single`, `--cpu-multi 4`, `--memory 64`, or `--io 24`. Pass `10` to print ten steps at one-second intervals and try stopping the process with **Q**.

To monitor your own program, pass the path to its executable followed by any arguments. The `run` command is optional.

```powershell
.\build\BuildScope.exe run .\my-program.exe .\input.txt
```

The child process runs in the directory containing its executable. In this example, the program resolves `.\input.txt` relative to that directory. The child's standard input is connected to `NUL`.

## Measure a GCC build

The [multi-file example](examples/multi_file) builds three translation units, including two named `step.cpp` in different directories. The linked program prints `Example result: 42`.

```powershell
$gccPath = (Get-Command g++ -CommandType Application).Source
$buildDir = (Resolve-Path .\build).Path
$exampleArgs = @(
    'build', '--compiler', $gccPath, '--project-dir', '.\examples\multi_file',
    '--object-dir', "$buildDir\example-obj", '-o', "$buildDir\example.exe",
    '--cflag', '-std=c++20', '--cflag', '-O2', '--cflag', '-I', '--cflag', 'include files',
    '--ldflag', '-static-libgcc', '--', 'main.cpp', 'mesh/step.cpp', 'physics/step.cpp'
)
.\build\BuildScope.exe @exampleArgs
.\build\BuildScope.exe run .\build\example.exe
```

Specify the compiler path from the invoking directory. Source paths and relative object and output paths are resolved from `--project-dir`, which defaults to the current directory. The default object directory is `build/obj` within the project. Repeat `--cflag` and `--ldflag` for each GCC argument and list the sources after `--`.

BuildScope compiles the sources sequentially in a fresh object directory. `Build time` covers the entire build, `Summed compilation time` adds the durations of individual compilation steps, and `Linking time` measures the separate linker invocation. A successful build keeps its object files and places the executable at the requested output path.

Press **Q** in an interactive console to cancel the active GCC driver and skip the remaining stages. GCC subprocesses can take longer to exit.

## Reading the report

| Metric | What it measures |
| --- | --- |
| `Execution time` | Wall-clock time from calling the process creation API to detecting process exit. |
| CPU | Time spent in user and kernel mode. On the `core` scale, 100% is one logical processor's capacity. On the `total` scale, 100% is the combined capacity of all active logical processors. |
| Memory | Last live working set and private commit, peak working set reported by Windows, highest sampled private commit, and page faults. |
| I/O | Bytes and operations counted by Windows across files, pipes, and devices. Average rates cover the full run. |

Metrics cover the process BuildScope launches directly. Measuring computation and file output separately requires timers inside the monitored program. If a metric is unavailable, the report shows `N/A` or labels the last successful sample.

## Runtime tests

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
- [src/build](src/build) — GCC compilation and linking.
- [src/utils/UniqueHandle.hpp](src/utils/UniqueHandle.hpp) — RAII wrapper for Windows handles.
- [examples](examples) — the multi-file GCC project, IPC examples, and runtime workloads.
- [tests](tests) — runtime checks T01–T48.
