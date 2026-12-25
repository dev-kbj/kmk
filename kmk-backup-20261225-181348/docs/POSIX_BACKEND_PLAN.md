# POSIX backend preparation (design only)

状态：**本轮只建立后端边界与接口，不编写 `backend_posix.c` 的实际实现。**
当前可构建、可运行的唯一后端是 `backend_win32.c`。

## 已完成的架构准备

`kmk.h`、`main.c`、`lang.c`、`compile.c`、`tui.c` 已经不再包含 `windows.h`，
也不再直接调用 Win32 API / 使用 `DWORD`、`HANDLE`、`CRITICAL_SECTION` 等类型。
所有平台相关能力统一声明在 `backend.h`，当前由 `backend_win32.c` 实现。

后端契约按能力分成以下组：

| 能力组 | backend.h 接口 | Windows 实现 | POSIX 计划 |
|---|---|---|---|
| 锁 | `kmk_lock_*` | `CRITICAL_SECTION` | `pthread_mutex_t`（或纯原子自旋锁） |
| 条件变量 | `kmk_cond_*` | `CONDITION_VARIABLE` | `pthread_cond_t` |
| 事件 | `kmk_event_*` | `CreateEvent` / `SetEvent` / `WaitForSingleObject` | mutex + condvar + signaled 标志 |
| 线程 | `kmk_thread_*` | `CreateThread` / Wait | `pthread_create` / `pthread_join` |
| 时间 | `kmk_os_monotonic_ms` / `kmk_os_sleep_ms` | `GetTickCount64` / `Sleep` | `clock_gettime(CLOCK_MONOTONIC)` / `nanosleep` |
| 文件/目录 | `kmk_os_path_*` / `kmk_os_dir_*` / `kmk_os_file_*` / `kmk_os_mkdir_one` / delete / move | Win32 file APIs | `stat/lstat`、`opendir/readdir`、`mkdir`、`unlink`、`rename` |
| 文本模式读取 | `kmk_os_read_entire_file` | `CreateFile`/`ReadFile` | `open`/`read` 或 `fopen` |
| shell 探测与命令 | `kmk_os_resolve_shell` / `kmk_os_run_shell` | cmd.exe / MSYS2 sh 探测、管道捕获 | `/bin/sh -c`、`fork/exec`、pipe + poll/waitpid |
| `$(shell)` | `kmk_os_popen` / `kmk_os_pclose` | CRT `_popen` | `popen/pclose` |
| 终端 | `kmk_console_open/size/restore`、`kmk_os_write_stdout` | Win32 Console VT + UTF-8 CP | `isatty/termios`、ANSI、`ioctl(TIOCGWINSZ)` |
| 环境 | `kmk_os_setenv` / `kmk_os_prepare_environment` | SetEnvironmentVariable + MSYS2 PATH | `setenv`（准备步骤可空操作） |
| 自替换 | `kmk_os_internal_mode` / `kmk_os_finish_self_replace` | 重命名运行中镜像、延迟清理 helper | POSIX 可直接 `unlink` 自身镜像，不需要延迟 helper |

## POSIX 实现时必须补齐的语义

1. **路径与文件名**
   - Windows 后端按 `\` / `/` 混合路径和大小写不敏感处理；POSIX 后端按 `/` 和文件系统大小写语义处理。
   - `kmk_stricmp` 目前只是 ASCII 大小写无关比较，主要用于 Windows 路径/选项；POSIX 实现时要检查所有调用处是否应改为字节比较。
   - Windows 的 `.exe` 自动后缀查找（`vm_entry -> vm_entry.exe`）只应在 Windows 做。
2. **通配符**
   - `kmk_os_dir_open(pattern)` 在 Windows 用 `FindFirstFile` 接受最后一级 `*`/`?`；
     POSIX 版需用 `glob(3)` 或自行匹配 `fnmatch`，返回同样排好序的结果。
3. **命令执行与退出码**
   - Windows 用 `cmd.exe /C` 或 MSYS2 `sh -c`，并按平台规则重建命令行；POSIX 后端直接 `fork/execve` shell，用 `pipe/poll` 捕获 stdout+stderr。
   - `KmkProcessResult.exit_code` 要保持“命令未启动”和“启动后返回非零”的区别。
4. **终端**
   - 需要在非 Windows 终端的 `KmkConsole.native=0` 路径（如 pty）保持 env `KMK_TUI`/`TERM` 检测；
     POSIX `kmk_console_open` 可返回 0，让 TUI 走现有 ANSI/TERM 分支，后续再补 `TIOCGWINSZ`。
5. **线程取消/退出**
   - 当前调度器不杀正在运行的子进程。POSIX 实现保持这一行为；Ctrl+C 留给进程组处理。
6. **编译临时目录**
   - `prepare_child_temp` 在核心层用 `kmk_os_mkdir_one/setenv` 创建 `.kmk-tmp-*`；POSIX 下同样适用。
7. **自更新**
   - `compile.c` 仅通过后端函数做“重命名当前镜像、失败回滚、成功清理备份”。
     POSIX 后端可以在运行时直接删除旧 inode，但接口语义保持一致。
8. **构建系统选择**
   - 当前 `KMakeScript` / `Makefile` 显式列出 `backend_win32.c`。
   - POSIX 正式实现时再增加 `backend_posix.c` 或按 `uname` 选择；在实现之前，Linux/macOS 上**仍然不能编译**。

## 当前尚未编写的部分

- `backend_posix.c` 全部函数实现（本轮明确不做）。
- POSIX 终端原生尺寸探测、原始模式恢复。
- POSIX 专用自更新测试、POSIX 下 MakeMode `$(shell)` 与 shell 引号回归。
- 任何 CI/交叉编译验证。
