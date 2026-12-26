# POSIX 后端

状态：已实现，并在 Debian 12（gcc 12.2，`-std=c11 -O2 -Wall -Wextra -pthread`）上构建和回归通过。

`backend.c` 会自动选择后端：`_WIN32` 选 `backend_win32.c`，Linux/其他 Unix 选
`backend_posix.c`。也可以用 `-DKMK_BACKEND=1` / `-DKMK_BACKEND=2` 显式覆盖。

## 接口映射

| `backend.h` 能力 | POSIX 实现 |
|---|---|
| `kmk_lock_*` | `pthread_mutex_t`（递归互斥量，对应 Win32 CRITICAL_SECTION 的语义） |
| `kmk_cond_*` | `pthread_cond_t` + `CLOCK_REALTIME` 绝对超时 |
| `kmk_event_*` | mutex + condvar + signaled 标志，支持自动/手动复位 |
| `kmk_thread_*` | `pthread_create` / `pthread_join` |
| `kmk_sem_*` | POSIX 命名信号量（`sem_open`）；进程间共享，所有者关闭时 `sem_unlink` |
| 时间 | `clock_gettime(CLOCK_MONOTONIC)` / `nanosleep` |
| 文件/目录 | `stat`/`lstat`、`opendir`/`readdir` + `fnmatch`、`mkdir`、`unlink`、`rename`、`rmdir` |
| `kmk_os_dir_*` | 最后一级组件用 `fnmatch` 匹配，按字节序排序；符号链接标记为 reparse |
| 文件时间戳 | `st_mtim`（macOS 为 `st_mtimespec`），以纳秒为单位返回 |
| shell 探测 | `kmk.conf` 的 `shell` → `KMK_SHELL` → MakeMode 的 `SHELL` → `/bin/sh`；按 PATH 解析 |
| 命令执行 | `pipe` + `fork` + `execv(shell, [shell, "-c", command])`，父进程读管道到 EOF 后 `waitpid` |
| `kmk_os_popen` | `popen`；`pclose` 的 wait status 转换成退出码（信号为 128+sig） |
| 终端 | stdout 为 tty 且 `TERM != dumb` 时 `native=1`；`ioctl(TIOCGWINSZ)` 取尺寸 |
| 自替换 | 重命名备份、链接、成功时 `unlink` 旧镜像（进程继续运行），失败时恢复备份 |
| 环境 | `setenv`；`path_prepend` 按 `:` 拆分，跳过不存在或已在 PATH 中的目录 |
| 配置 | `kmk.conf` 先当前目录、再可执行文件目录；支持 `path_prepend`、`shell` |

## 行为说明

* 路径使用 `/`，大小写按宿主文件系统语义；`kmk_os_full_path` 对已存在路径用
  `realpath`，对尚未生成的目标做词法规范化。
* Windows 的 `.exe` 自动后缀查找在 POSIX 上禁用（`compile.c` 中按 `_WIN32` 条件编译）。
* KMakeScript 和 MakeMode 的每条配方命令都是独立进程；stdout+stderr 合并捕获，上限
  256 KiB，超过后继续排空管道并标记 truncated。
* `kmk_os_run_shell` 在 fork 前设置 `FD_CLOEXEC`，避免并行 worker 的管道泄漏到其他子进程。
  子进程只调用 async-signal-safe 的 `dup2`/`open`/`close`/`execv`/`write`/`_exit`。
* 进程因信号死亡时 `exit_code = 128 + signal`；fork/exec 前失败时 `started = 0`、
  `exit_code = -1`，输出包含错误说明。
* 递归 make 的 jobserver 使用 `/dev/shm/sem.kmk-jobserver-*` 命名信号量；拥有者正常退出时
  `sem_unlink`。若进程被强杀，可能留下一个空的 semaphore 文件，可手工删除。
* POSIX 终端原生支持 ANSI，`kmk_console_open` 只确认 isatty/TERM，不修改 termios（kmk
  不读终端输入）；TUI 结束时恢复光标显示。
* `kmk_os_get_module_path` 在 Linux 用 `/proc/self/exe`，macOS 用
  `_NSGetExecutablePath`。其他 POSIX 若两者都不可用，自替换检测会关闭，但构建本身仍可用。
* POSIX 自重建成功后的清理通过 `unlink(backup)` 完成，不需要 Win32 的延迟清理 helper；
  `kmk_os_internal_mode` 在 POSIX 上返回 0。

## 构建

```sh
gcc -std=c11 -O2 -Wall -Wextra -pthread main.c lang.c compile.c tui.c backend.c -o kmk
# 或
make
```

## 验证摘要

* KMakeScript 双文件工程 `-Process 4`：并行编译、链接、运行、二次运行零命令、touch 后仅重编受影响目标；
* MakeMode：`wildcard`/替换引用/模式规则/自动变量/order-only 依赖/`$(shell ...)`/`!=`、
  `SHELL=/bin/bash`、`KMK_SHELL`、`kmk.conf` 的 `path_prepend`/`shell`；
* 递归 make `-j`：子 make 打开父 jobserver 的命名信号量，退出后无残留；
* 失败输出捕获与退出码、256 KiB 截断、信号退出码 143；
* `-StrictMode` 失败只清理本次产物并保留原有文件；
* PTY 30x100 下原生 TUI 尺寸/边框/进度/成功退出；
* POSIX 自重建成功，以及自重建命令失败时旧镜像回滚。
