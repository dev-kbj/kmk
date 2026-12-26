# kmk 1.0.0(Kbj Make)

`kmk(Kbj Make)` 是一个 C11 的类 GNU Make 构建工具，采用可插拔平台后端。已实现 Windows（`backend_win32.c`）和 POSIX/Linux（`backend_posix.c`）两个后端。默认读取当前目录下没有扩展名的 `KMakeScript`，用带标题栏和边框的彩色树状 TUI 显示编译过程；`-Delay MS` 可以放慢编译节奏、让文件一个一个编译，`-Refresh MS` 只调整画面重绘间隔。加上 `-MakeMode` 后读取 `Makefile`。

## 文件

| 文件 | 作用 |
|---|---|
| `main.c` | 命令行、环境探测、文件辅助函数 |
| `lang.c` | KMakeScript 解析器/解释器；Makefile 语法前端与变量展开 |
| `compile.c` | 依赖图、时间戳判断、调度器、N 个编译工作线程、编译节奏（Delay）控制、进程输出捕获、StrictMode 清理 |
| `tui.c` | 带标题栏/圆角边框的树、状态颜色、命令日志、诊断输出；按配置间隔整帧重绘 |
| `kmk.h` | 公共数据结构与接口 |
| `backend.h` | 平台无关的后端接口契约（锁、线程、文件、进程、终端） |
| `backend.c` | 编译期后端选择器：自动按平台选择，可用 `-DKMK_BACKEND=1/2` 覆盖；构建脚本只列它，不再写死 Win32 实现 |
| `backend_win32.c` | Windows 后端实现 |
| `backend_posix.c` | POSIX/Linux 后端实现（pthread、命名信号量 jobserver、fork/exec 输出捕获、TTY 尺寸探测） |
| `docs/POSIX_BACKEND.md` | POSIX 后端实现说明、平台差异与测试记录 |
| `KMakeScript` | 用 KMakeScript 构建 kmk 自身 |
| `Makefile` | 用 MakeMode 构建 kmk 自身 |

`main.c` / `lang.c` / `compile.c` / `tui.c` 不包含 `windows.h`，也不直接调用 Win32 API；所有平台相关操作都通过 `backend.h`。POSIX 后端的实现说明见 [docs/POSIX_BACKEND.md](docs/POSIX_BACKEND.md)。

渲染线程（主线程）只读取加锁的状态快照并输出；编译后端在独立线程中运行调度器，并创建 `-Process N` 个编译工作线程。工作线程不直接写终端。

## 编译

```powershell
cd kmk
gcc -std=c11 -O2 -Wall -Wextra -D_WIN32_WINNT=0x0601 main.c lang.c compile.c tui.c backend.c -o kmk.exe
```

Linux / POSIX（需要 gcc 和 pthread；在 Debian 12 + gcc 12.2 上验证）：

```sh
gcc -std=c11 -O2 -Wall -Wextra -pthread main.c lang.c compile.c tui.c backend.c -o kmk
# 或者使用仓库里的 Makefile（GNU make，或 kmk -MakeMode）
make
```

也可以直接让 kmk 构建自己，包括在 `kmk.exe` 正在运行时重新链接 `kmk.exe`：

```powershell
.\kmk.exe -Delay 800                       # 读取 KMakeScript，逐文件编译并重新链接自身
```

工具链目录和 shell 写在 `kmk.conf` 配置文件里（见下方“配置文件和路径”）

Windows 不允许写入正在运行的 exe，所以当某条即将执行的规则目标就是当前 kmk 进程自身时：

1. kmk 先把正在运行的旧镜像重命名为 `kmk.exe.kmk-old-<pid>-<tick>`，让链接器可以在原路径正常写出新的 `kmk.exe`。
2. **链接成功**：新 exe 已就位；旧进程退出后，新 exe 的内部清理模式会删除那个旧镜像备份。成功结束后不会留下 `.kmk-old-*`。
3. **链接/构建失败（含 StrictMode）**：kmk 删除失败或半成品的新文件，把旧镜像恢复为 `kmk.exe`；StrictMode 不会把恢复后的旧 exe 当作本次产物删除。失败的旧版本仍然可以运行。
4. 重建成功或失败都会清理 `.kmk-tmp-*` 与备份；只有强制杀进程等极端情况可能留下 `.kmk-old-*`，可手动删除（若 `kmk.exe` 缺失则改名回去即可）。

因此在这个 kmk 工程里直接运行 `.\kmk.exe -Process 4` 或 `.\kmk.exe -Delay 800` 会安全地更新自己

POSIX 后端沿用同一套重命名/回滚流程；成功后旧进程的镜像通过 `unlink` 清理（已运行的可执行文件被删除后仍会继续运行到退出），失败时把旧镜像恢复回原路径。

## 命令行

```text
kmk [选项]

  -Process N    并行编译工作线程数，1..128，默认 1
  -MakeMode     读取当前目录 Makefile，而不是 KMakeScript(注意对于GNU Make支持不完善！)
  -StrictMode   构建失败时清理本次产生的产物（含新建目录）
  -Force        删除本次可达且带配方的目标文件后全部重编；
                始终跳过正在运行的 kmk.exe（自构建仍走重命名/回滚替换）
  -Target NAME  只构建指定目标（可选；默认构建 Makefile 的默认目标，
                KMakeScript 构建所有没有上层依赖的根目标）
  -Delay MS     放慢编译节奏：每个任务执行前暂停 MS 毫秒，并自动单任务串行
                0..60000，默认 0（关闭）；例如 -Delay 800 一个一个编译
  -Refresh MS   TUI 重绘间隔（毫秒，10..10000，默认 100）
                只影响界面刷新快慢，不影响编译速度
  -Help         帮助
  -Version      版本
```

`-Process N` 也可写成 `-Process=N`。`-Delay MS` 也可写成 `-Delay=MS` 或 `-DelayMs MS`；`-Refresh MS` 也可写成 `-Refresh=MS` 或 `-RefreshMs MS`。选项大小写不敏感。

想体验“一个一个编译”的效果，最直观的是：

```powershell
.\kmk.exe -Delay 800
```

`-Delay` 大于 0 时会自动把并行度限制为 1（即使同时写了 `-Process 4`，标题栏也会显示 `jobs 1`）；每个目标进入运行状态后先保持绿色暂停 `MS` 毫秒，再真正启动编译器。编译器完成后下一个目标才变绿，因此同一时刻只有一个是绿色编译中。`-Delay 0` 关闭节奏限制，恢复 `-Process N` 的正常并行速度。

返回值：`0` 成功；`1` 编译/构建失败；`2` 用法或脚本/Makefile 语法错误。

## KMakeScript

### 最小示例

```text
Collecting {
    TargetExe = app.exe
    Compiler = gcc
    CFlags = -std=c11 -O2 -Wall
    LdFlags = -lm
    SrcList = List{src/*.c main.c}
    Headers = List{Glob(include/*.h)}
}

Working {
    CompileObj : {Compiler} {CFlags} -c {FirstDep} -o {Target}
    LinkExe : {Compiler} {Deps} {LdFlags} -o {Target}
}

Processing {
    For Item In {SrcList} {
        {AsFlat}.o @CompileObj <- {Item}
        {TargetExe} <- {AsFlat}.o
    }
    {TargetExe} @LinkExe
}
```

### 词法规则

* 以 `#` 开头的行是注释；空行忽略。文件可为 UTF-8，支持 CRLF 与 BOM。
* 变量名、Working 处理方式名、For 循环变量使用 PascalCase（首字母大写，仅字母/数字/下划线）。小写开头的变量会被报语法错误。
* 单值直接赋值：`Compiler = gcc`。引用变量：`{Compiler}`。
* 列表：`List{a.c b.c}`、`List{src/*.c main.c}`、`List{Glob(include/*.h)}`。列表项可以引用变量并展开：`List{{SrcList} tool/util.c}`。支持双引号保留含空格的单个项。
* 列表内的 `*`、`?` 通配符和 `Glob(模式)` 会按字节序排序展开；无匹配为空。`Glob` 匹配目录部分中的通配符不受支持（最后一级匹配即可）。
* 一次赋值立即展开 RHS；之后被引用的变量不会自动跟踪原变量变化。
* 控制流（可嵌套）：

```text
If {Mode} == debug {
    CFlags = -O0 -g
} Else If {Mode} == release {
    CFlags = -O2
} Else {
    CFlags = -O1
}

If Exists(src/alpha.c) {
    HasAlpha = yes
}

For Item In {SrcList} {
    ...
}
For Item In {a.c b.c} {    # 也支持直接写列表
    ...
}
```

* `If` 条件支持：`{A} == {B}`、`{A} != {B}`、`Exists(路径)`、`Not ...` / `!` 取反，以及非空即真的表达式（空、`0`、`false`、`no`、`off` 为假）。
* `switch` / `Switch` / `SWITCH` 一律报语法错误，不提供 switch。
* 代码块顺序可变；求值时先执行 `Collecting`，再执行 `Processing`。`Working` 定义在整份脚本中收集。`Collecting` 与 `Processing` 必须存在，`Working` 在无 `@Rule` 时可省略。
* `If`、`For` 块的开头 `{` 必须在该行末尾；闭合 `}` 单独一行（`} Else {` 可写在同一行）。不支持单行紧凑块。

### Working 自动占位符

以下名称在 Working 命令模板中优先于同名用户变量：

| 占位符 | 含义 | `build/src.alpha.o` 为例 |
|---|---|---|
| `{Target}` | 当前目标名 | `build/src.alpha.o` |
| `{FirstDep}` | 第一个依赖 | 该目标的第一个依赖 |
| `{Deps}` | 所有依赖，空格分隔 | `src/alpha.c` |
| `{Stem}` | 目标去掉最后一个扩展名 | `build/src.alpha` |
| `{Dir}` | 目标所在目录，无目录为 `.` | `build` |
| `{AsFlat}` | 目标将 `/`、`\` 换成 `.` 后，去掉最后一个扩展名 | `build.src.alpha` |

`{AsFlat}` 是通用规则：不要求目标以 `.o` 结尾，只去掉最后一个扩展名。例如 `foo.tar.gz -> foo.tar`、`src/sub/foo.c -> src.sub.foo`。

在 `Processing` 的 `For` 循环中，`{AsFlat}` 由当前循环项计算：

```text
For Item In {SrcList} {       # Item = src/sub/foo.c
    {AsFlat}.o @CompileObj <- {Item}     # 展开为 src.sub.foo.o @CompileObj <- src/sub/foo.c
    {TargetExe} <- {AsFlat}.o
}
```

因此 `{AsFlat}.o` 生成 `src.sub.foo.o`；`{TargetExe} <- {AsFlat}.o` 会把对象文件追加到可执行目标的依赖列表。目标名里出现 `/` 时，kmk 会在执行该目标的命令前自动创建缺失的父目录。

### Processing 关系语法

```text
目标 [其他目标...] [@处理方式] [<- 依赖1 依赖2 ...]
```

* `@Rule` 必须紧跟在目标列表之后、`<-` 之前。
* 同一条关系可以省略 `<-`（只绑定处理方式，例如 `{TargetExe} @LinkExe`），也可以省略 `@Rule`（只追加依赖）。
* 同一个目标可以有多条关系，依赖会累积；重复依赖自动去重。
* 一个目标绑定两种不同的处理方式会报错；未定义的 `@Rule`、未知变量/占位符也会报错并给出行号。
* 没有规则、也没有依赖的叶子必须是已存在的源文件，否则报 `No rule to make target`。

### 构建语义

* 类似 make：目标不存在，或任一依赖比目标新/本次已更新时，才运行该目标的命令。源文件只比较时间戳。
* KMakeScript 默认构建所有“没有被其他目标依赖”的显式根目标（例如 `app.exe`、额外的测试输出）。`-Target NAME` 可以只构建一个目标。
* 任一命令失败后不再派发新任务；已经运行的命令允许完成。其上层依赖被阻塞并标红。默认**保留**所有已产生/失败的产物。
* 命令通过 shell 执行：Windows 上 KMakeScript 默认 `cmd.exe`（可用 `KMK_SHELL` 指向 sh/bash）；POSIX 上默认 `/bin/sh`，通过 `execv(shell, [shell, "-c", command])` 执行。捕获的 stdout/stderr 在失败时显示；成功的非空输出也会显示在报告中。
* 命令输出上限 256 KiB（超出部分丢弃并标记 truncated）。

### 编译子进程的临时目录

某些 Windows 账户/安全策略会拒绝对 `%LOCALAPPDATA%\Temp` 的写入，gcc 会报 `Cannot create temporary file in ...\Temp\: Permission denied`（即使当前用户是 Administrator，系统临时目录的 ACL 看起来也正常）。为避免这类环境问题：

* 每次构建开始时，kmk 在当前工程目录创建一个唯一的 `.kmk-tmp-<pid>-<tick>` 目录，并且**只对 kmk 启动的编译器/配方子进程**把 `TEMP`、`TMP`、`TMPDIR` 指向这个目录；不修改用户或系统的环境变量。
* 构建成功或失败、调度结束后都会递归删除该目录。StrictMode 的构建前快照在创建它之前拍摄，StrictMode 清理对比之前会先把它删除，因此临时文件不会被计入构建产物。
* 若工程目录不可写导致临时目录创建失败，则回退使用原来的 `TEMP`。
* 正常退出不会残留 `.kmk-tmp-*`；只有进程被强制结束时可能残留，可手动删除。

## TUI

运行于真实控制台时，kmk 启用 ANSI/VT 转义、UTF-8 代码页、隐藏光标并整帧重绘。TUI 采用双线方框外框（`╔═╗` / `║` / `╠═╣` / `╚═╝`）、`◆` 品牌标题、`·` 分隔的元数据、薰衣草色 `✦` 分区标题、重线树形连接符 `┣━ / ┗━ / ┃`、实线分区线、实时进度条、约 20 行上限的聚焦树和纯 ASCII 标签的状态栏，避免歧义宽度符号造成终端折行。

```text
╔═ ◆ kmk 1.0.0 ══════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════  KMakeScript  ·  jobs 1  ·  1.9s  ·  ⠧ compiling  ═╗
║ ━━━━━━━━━━──────────────────────────────────────────────────────  17%  1/6                                                                                                                             ║
║ focus: kmk.exe > lang.o                                                                                                                                                                                ║
║ kmk.exe                                                                                                                                                                                                ║
║ ┣━ main.o                                                                                                                                                                                              ║
║ ┃  ┗━ main.c                                                                                                                                                                                           ║
║ ┣━ lang.o                                                                                                                                                                                              ║
║ ┃  ┗━ lang.c                                                                                                                                                                                           ║
║ ┣━ compile.o                                                                                                                                                                                           ║
║ ┃  ┗━ compile.c                                                                                                                                                                                        ║
║ ┣━ tui.o                                                                                                                                                                                               ║
║ ┃  ┗━ tui.c                                                                                                                                                                                            ║
║ ┗━ backend.o                                                                                                                                                                                           ║
║    ┗━ backend.c                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
╠═ ✦ Commands (2) ═══════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════╣
║ [done] gcc -std=c11 -O2 -Wall -Wextra -D_WIN32_WINNT=0x0601 -c main.c -o main.o                                                                                                                        ║
║ [run ] gcc -std=c11 -O2 -Wall -Wextra -D_WIN32_WINNT=0x0601 -c lang.c -o lang.o                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
║                                                                                                                                                                                                        ║
╠════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════╣
║ 1 running   4 waiting   6 done                                                                                                                                                                         ║
║ running   waiting   done   failed                                                                                                                                                                      ║
╚════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════════╝
```
* **固定高度卡片布局**：交互帧始终填满可用高度（终端行数少 1 行留出收尾换行），行数不足的位置用带边框的空白行补齐；不再随任务数量伸缩。
* **进度条**：标题栏下方一行实时进度条，按“已完成/全部带配方的可达目标”计算百分比，`━` 已完成为青/绿/红色，`─` 未完成；右侧显示百分比和 `完成数/总数`，成功结束时为 100%。
* **树最多约 20 行**：树区域占用行数上限为 20（小窗口按实际可用高度缩小）。完整树放不下时自动进入聚焦模式：以当前正在编译的任务为中心显示一窗树行，并用 `... N lines above/below` 提示隐藏的上下文。
* **`focus:` 常驻**：树区域第一行总是显示 `focus:` 面包屑（例如 `focus: kmk.exe > main.o`），指向当前正在编译的任务；完整树能放下时也一样显示，此时下面接完整树而不是折叠窗口。构建结束后指向失败任务或最后执行的任务。
* **Commands 固定保留最近 8 条**：始终为命令历史预留 8 个带边框的行槽位，未用完的槽位显示为空行；超过 8 条时只显示最新 8 条，较早条目滚出。
* 主线程渲染；后端调度线程 + N 个工作线程执行命令。状态由临界区保护，渲染不阻塞进程 I/O。
* 默认每约 100 ms 重绘一次；`-Refresh MS` 只调节画面刷新间隔（10..10000 ms），不会让编译器变慢。构建结束会立刻唤醒渲染线程画出最终帧，不需要等满一个刷新周期。
* **`-Delay MS` 才是放慢编译速度的参数**：每个任务在启动命令前暂停 `MS` 毫秒，并强制一次只运行一个任务。使用 `-Delay 800` 时，标题栏显示 `jobs 1`；一个文件保持绿色约 0.8 秒，完成后才轮到下一个，形成清晰的“一个一个编译”节奏。配合默认 `-Refresh 100` 或 `-Refresh 200` 观看最自然；`-Delay 0` 恢复并行的原生速度。
* **Commands 是滚动历史，保留最近 8 条实际执行的命令**：运行中为绿色 `[run ]`，成功后变暗为 `[done]`，失败为红色 `[fail]`；条目不会因为任务成功或整个构建成功而清空，只有在第 9 条命令出现时才淘汰最旧的一条。超过 8 条时，即使需要裁剪树，Commands 的 8 行也优先保留（极小窗口除外）。多行 Make 配方用 `;` 合并为一条显示。
* 失败节点的命令、退出码与 stderr/stdout 尾部随最终画面显示。
* 小窗口会自动裁剪树/命令日志并提示还有多少行；标题栏、边框、汇总行、图例优先保留，每行宽度与终端列数严格对齐。
* 输出被重定向（或 `KMK_PLAIN=1`）时自动退为逐事件纯文本日志，树使用 ASCII 连接符；不会产生每秒十次的日志洪水。

运行时调试用环境变量（不需要用来配置工具链）：

| 变量 | 作用 |
|---|---|
| `KMK_SHELL` | 强制指定 shell；Windows 下 sh/bash 按 `-c` 调用、其他按 cmd `/C` 调用；POSIX 下以 `-c` 调用该可执行文件 |
| `KMK_PLAIN=1` | 禁用交互 TUI，使用纯文本事件模式 |
| `KMK_TUI=1` | 即使在管道/伪终端中也强制 ANSI TUI（便于测试捕获） |
| `KMK_COLS` / `KMK_LINES` | 伪终端模式下的显示尺寸 |

## 配置文件和路径

kmk 启动时先读当前目录的 `kmk.conf`，没有则读 exe 所在目录的 `kmk.conf`。这是普通文本 `key = value` 文件，`#` 开头为注释，不需要引号（含空格路径可用双引号包住整个值）。当前机器的配置已写入 `kmk\kmk.conf`，并同步了一份 `chaos_vm\kmk.conf`：

```ini
path_prepend = C:\msys64\ucrt64\bin; C:\msys64\usr\bin
shell = C:\msys64\usr\bin\sh.exe
```

支持的键：

| 键 | 作用 |
|---|---|
| `path_prepend` | Windows 用分号分隔，POSIX 用冒号分隔；只把实际存在且尚未在 PATH 的目录前置到**当前 kmk 进程**的 PATH，不修改系统/用户环境变量 |
| `shell` | 指定 shell 完整路径；优先于自动探测和 API 环境变量 |
| `msys2_root` | 可选；仅 Windows 使用，用于在 `<root>\usr\bin\sh.exe` 探测 shell |

`KMK_SHELL` 环境变量仍可作为临时调试覆盖；正常配置请写进 `kmk.conf`。`KMK_PATH_PREPEND` 和 `MSYS2_ROOT` 环境变量已不再读取。

POSIX 配置示例：

```ini
path_prepend = /usr/local/bin:/opt/toolchain/bin
shell = /bin/bash
```

仓库自带的 `kmk.conf` 是 Windows 路径；在 POSIX 上这些目录不存在会被跳过，shell 也会回退到自动探测的 `/bin/sh`。POSIX 下也可以写 `shell = bash`（按 PATH 解析）。

## StrictMode

`-StrictMode` 只在构建失败（退出码 1）时清理：

1. 构建开始前对当前目录做递归快照。
2. 本次运行写出的目标（包括被覆盖的旧目标、失败命令改写的目标）若发生变化则删除。
3. 删除 kmk 为输出目标自动创建的所有父目录（递归删除其中内容）。
4. 对比快照，删除当前目录中构建期间新增的文件，并按深度从深到浅删除新增目录。
5. 构建前已存在的其他文件/目录（即使为空）不删除；例如已存在的 `build/` 中的哨兵文件会保留。

内置删除规则和额外产物均可清理；构建成功的产物在后续节点失败时同样被 StrictMode 清除。成功构建不受 StrictMode 影响。

## -MakeMode：Makefile 兼容层

在 Makefile 所在目录运行 `kmk -MakeMode -Process N`。实现了常见 GNU Make 子集：

* 变量：`=`、`:=`、`::=`、`+=`、`?=`、`!=`；递归/简单展开语义；`override` / `export` 前缀；`undefine`。
* 引用：`$(VAR)`、`${VAR}`、`$@`、`$<`、`$^`、`$+`、`$?`、`$*`、`$|`（order-only 依赖）、`$(@D)`、`$(@F)`、`$(@)`、单字符 `$x`、`$$`；`$(VAR:.c=.o)` / `$(VAR:%.c=%.o)` 替换引用。
* 函数：`wildcard`、`patsubst`、`subst`、`strip`、`sort`、`words`、`word`、`wordlist`、`firstword`、`lastword`、`notdir`、`dir`、`basename`、`suffix`、`addprefix`、`addsuffix`、`filter`、`filter-out`、`findstring`、`join`、`foreach`、`if`、`or`、`and`、`call`、`value`、`origin`、`flavor`、`abspath`、`realpath`、`shell`、`info`、`warning`、`error`、`eval`。
* `$(eval text)`：先展开参数，再把结果作为 Makefile 片段解析，可用于动态定义变量和生成规则（包括 `目标: ; 配方` 内联规则）；顶层独立函数引用现在也会展开以执行其副作用（例如 `$(eval ...)`、`$(info ...)`）。
* `define NAME ... endef`：支持多行递归变量、`:=` / `::=` 简单展开、`+=` 追加和 `?=` 条件定义；可与 `$(eval)` 组合成模板。暂不支持嵌套 `define`。
* **目标特定 / 模式特定变量**：支持 `debug: CFLAGS += -g`、`%.o: CFLAGS += -DPAT`，运算符支持 `=`、`:=`、`+=`、`?=`；目标自己的精确变量优先于模式变量，并会沿依赖链传递给前置依赖（子目标自己的定义优先）。
* **递归 make**：内置 `MAKE` 指向当前 kmk.exe 的带引号路径；`MAKELEVEL` 自动递增并传入子 make。支持 `$(MAKE) -C subdir`、`-C DIR`、`-f FILE`、`-j N`（`-Process` 别名，裸 `-j` 上限 128）、`-B`（`-Force` 别名）；命令行 `VAR=value` 变量覆盖会通过 `KMK_CMDLINE_VARS` 传给递归 kmk，并优先于普通 Makefile 赋值。
* **递归 jobserver**：顶层 `-j N`/`-Process N` 且 N>1 时创建命名信号量，递归 kmk 自动打开并共享令牌，总并发不超 N；递归 make 命令不占用父进程令牌，避免递归死锁。`MAKEFLAGS`/`MFLAGS` 传递 `-MakeMode` 和 `-j`；当前 jobserver 传输是 kmk 进程间的命名信号量，不是 GNU make 的 POSIX 管道路由协议。
* 规则：显式规则、多目标、模式规则（`%.o: %.c`）、静态模式规则（`$(OBJS): %.o: %.c`）、`.PHONY`、`.DEFAULT_GOAL`、`include` / `-include` / `sinclude`、行尾 `; recipe` 内联配方。
* **order-only 依赖**：`目标: 普通依赖 | 仅顺序依赖` 中的 `|` 后依赖会被构建和等待，但不参与时间戳判断；`$^`/`$+`/`$?` 不包含它们，`$|` 单独给出。构建目录 `| ./build` 不再导致目标每次都被认为过期。
* **新增 GNU Make 特殊目标（全局语义）**：`.IGNORE` 忽略配方失败并按成功处理；`.DELETE_ON_ERROR` 在配方失败且目标已被改写时删除该目标；`.NOTPARALLEL` 强制 `jobs=1`；`.ONESHELL` 把整段配方交给同一个 shell 执行（已验证同一 shell 内变量可跨配方行使用）。其余 `.SILENT`、`.PRECIOUS` 等仍为未实现/仅兼容解析，见下方限制。
* **`vpath` / `VPATH` 文件查找**：支持 `vpath %.c dir1 dir2`（多条规则按声明顺序查找、`vpath pattern` 清除、`vpath` 清空），也支持 `VPATH = dirs`。在解析模式规则的前置依赖时，如果 `io.c` 不在当前目录，会到搜索目录中找到 `./io/io.c`，并让 `$<` 使用找到的路径。也支持由变量/函数动态生成的 vpath 路径，例如 `vpath %.c $(sort $(dir $(SOURCES)))`。
* 条件：`ifeq` / `ifneq`（`(a,b)` 与引号形式）、`ifdef` / `ifndef`、`else`、`else ifeq` / `else ifneq` / `else ifdef` / `else ifndef` 链、`endif`，可嵌套；支持带反斜杠续行。内置 `CURDIR`（当前目录，正斜杠形式）。
* 自动变量 `$?` 根据目标/依赖时间戳与本次已更新状态实时计算；隐式规则按模式顺序选择第一条可行规则，并可为链式模式规则使用前先判断能否生成。
* Windows 可执行文件后缀兼容：MakeMode 下目标写作 `vm_entry` 而 `gcc -o vm_entry` 生成 `vm_entry.exe` 时，存在性与时间戳判断会使用 `vm_entry.exe`，第二次构建不会无意义地重复链接。
* 配方行逐个在独立 shell 中执行，首个失败即停止；`@`、`-`、`+` 前缀被识别：`@`/`+` 仅移除，`-` 让该行失败后继续。
* 没有 recipe 的 `all:` 等聚合目标合法；`.PHONY` 目标每次运行；时间戳未变时增量为空操作。
* `SHELL` 变量可指定 shell（`cmd` 或 sh 类路径）。Windows 未指定时 kmk 优先探测 MSYS2 `sh.exe`：探测成功则使用 POSIX sh（便于 `rm`/`mkdir -p`/多行配方），失败或受安全令牌限制时回退到 `cmd.exe`；也可用 `KMK_SHELL` 强制。POSIX 默认 `/bin/sh`，Makefile 的 `SHELL` 指向可执行文件时使用它，否则回退 `/bin/sh`；`kmk.conf` 的 `shell` 和 `KMK_SHELL` 同样有效。

MakeMode 的 shell 回退说明：Windows 的 cmd 模式仍可运行 `gcc` 等原生命令；Unix 工具需要可用的 MSYS2 sh。`kmk` 仍不是完整 GNU Make：不实现 `.SILENT`、`.PRECIOUS`、`$(file)`、双冒号规则、`.SECONDEXPANSION`、`-n`/`-k` 等高级特性；递归 jobserver 仅兼容 kmk 自身递归，不与 GNU make 的 POSIX 管道 jobserver 互通。`vpath/VPATH` 目前用于模式规则前置依赖的文件查找。`$(shell ...)` / `!=` 在 Windows 通过当前 CRT 的 `_popen`（cmd）运行，在 POSIX 通过 `popen`（`/bin/sh`）运行。未实现或特殊的语法会尽量报错，而不会静默改变构建目标。

## ktest：独立 C 编写的 TUI 自动测试工具（在dev-kbj/ktest下不在这里）

ktest 已拆到独立目录 `..\ktest`，使用 C11 + Win32 API 编写，不依赖 Python、kmk 源码或第三方库。

```powershell
.\build.cmd          # 编译 ktest.exe
.\ktest.exe          # 默认测试 ..\kmk\kmk.exe
.\ktest.exe --case success --verbose
.\ktest.exe --kmk ..\chaos_vm\kmk.exe
.\ktest.exe --keep
```

它会在独立临时目录生成 Makefile、启动真实 kmk、强制 TUI 并通过管道捕获原始 ANSI，验证边框、颜色、成功/失败状态、命令历史、增量与 Delay 串行行为。用例：`success`、`failure`、`incremental`、`parallel`、`large`。
## 验证

已使用 MSYS2 UCRT64 GCC 16.2.0 编译通过（`-Wall -Wextra` 无警告），并验证：

* KMakeScript 自举成功；随后二次运行增量为空操作；
* `For`/`If`/`Else If`、`Glob`、`List` 嵌套展开、全部 Working 占位符、源文件修改后的增量重编译；
* 新边框 TUI：80x28 下 `-Refresh 300` 约 4.5 秒捕获 17 帧（默认 100ms 时约 43 帧）；标题栏、圆角边框、分区线、颜色、诊断区以及 70x14 小窗口 13 行内的自适应裁剪全部通过检查；
* `-Delay` 编译节奏：12 个任务的工程加 `-Process 4 -Delay 150` 时标题栏为 `jobs 1`，总耗时约 3.0 秒；`-Delay 250` 下捕获的 41 个 TUI 帧中每个中间帧最多只有 1 条 `[run ]` 命令（严格串行、逐个变绿），结束后标题栏为 `✓ SUCCESS`。
* Commands 历史：同一工程共执行 12 条命令，成功后的最终画面仍显示 `Commands (8)`，恰好保留最新 8 条（7 条编译 + 1 条链接），状态全部为 `[done]`；较早命令被滚出，构建成功后没有被清空。
* 临时目录权限修复：把子进程的 `TEMP/TMP` 指向无写入权限的目录以复现 `gcc: Cannot create temporary file ... Permission denied` 后，使用新版 kmk 仍可成功编译运行；成功/失败后 `.kmk-tmp-*` 均自动删除。StrictMode 失败仍正确移除产物且不把临时文件计入清理统计。
* 运行中自重建：删除 `main.o` 后直接运行 `.\kmk.exe -Process 4`，成功编译并重新链接正在运行的 `kmk.exe`（mtime 更新、备份随后自动删除、新程序可运行）；删除 `compile.o` 后走 `-MakeMode` 同样成功。
* 自重建失败回滚：在临时副本中制造链接期 `multiple definition` 错误并加 `-StrictMode`，旧 `kmk.exe` 被完整恢复且可运行，没有 `.kmk-old-*` / `.kmk-tmp-*` 残留，StrictMode 只清理了本次产生的 `.o`。
* 真实 GNU Make 工程 `chaos_vm`：用 `-MakeMode -Process 4` 从空 `build` 成功编译 10 个源文件并静态链接出可运行的 `vm_entry.exe`；`vpath %.c $(sort $(dir $(SOURCES)))` 将 `io.c` 等解析到各自源码目录，`| ./build` 作为 order-only 目录依赖；再次运行是零命令的增量空操作；只修改 `io/io.c` 时只重新编译 `io.o` 并重新链接。
* 多后端重构后：`main.c` / `lang.c` / `compile.c` / `tui.c` 无任何直接 Win32 API 调用；Windows 后端自举编译 5 个 C 文件成功，自更新回归、chaos_vm 增量/单文件重编、管道 ANSI TUI 捕获均通过。
* GNU Make 新增语法自测：`ifeq / else ifeq / else` 与 `ifneq / else ifneq` 链输出正确；`$(findstring bc,abcd)=bc`、未命中为空、`$(join a b c,.c .o)=a.c b.o c`、`$(wordlist 2,3,one two three four)=two three`、`CURDIR` 为当前目录。
* `$(eval)` 自测：`$(eval EVALVAL := $(findstring ok,book)-yes)` 后再用 `$(eval EVALVAL += plus)` 得到 `ok-yes plus`；`$(eval gen: ; @echo gen-ok)` 成功生成并执行新规则 `gen`。
* `define/endef` 自测：两行 `MSG` 经 `$(words)` 得 2、`$(word 2)` 得 `beta`；`define SIMPLE :=` 的简单展开保留 `one two`。
* `ktest` 对最终版本运行 5 个用例全部通过；它自建临时 Makefile，不依赖 chaos_vm。
* 新版双线 TUI 实测：`KMK_LINES=32`、`KMK_COLS=100` 时帧固定 31 行且每行 100 列，四角为 `╔ ╗ ╚ ╝`；40 个目标的工程中树区域限制在 16 行（上限 20），中间帧显示 `focus: all > t06` 和 `... 3 lines above / ... 31 lines below`，进度条从 `0% 0/40` 经 `13% 5/40` 到 `100% 40/40`；最终帧含 `SUCCESS`。
* 失败默认保留产物；StrictMode 清除新目标、覆盖产物、配方自建文件/临时目录，且保留构建前原有文件/目录；
* MakeMode：自举 Makefile、`wildcard`/`patsubst`/`foreach`/条件/`include`/函数、模式规则与静态模式规则、自动变量、多行配方、`-` 忽略错误、`-Target clean`、失败保留与 StrictMode。

Linux/POSIX 后端（Debian 12，gcc 12.2，`-std=c11 -O2 -Wall -Wextra -pthread` 无警告）已验证：

* `-Process 4` 构建双文件 KMakeScript 工程、运行产物、二次运行零命令、修改一个源文件后只重编受影响目标；`Glob` 通配符和 UTF-8 文件名可用；
* MakeMode：`wildcard`/替换引用/模式规则/自动变量/order-only 依赖/`$(shell ...)`/`!=`、`SHELL=/bin/bash`、`KMK_SHELL`、`kmk.conf` 的 `path_prepend`/`shell`；
* 递归 make `-j`：子 make 通过命名信号量共享 jobserver，运行后 `/dev/shm/sem.kmk-jobserver-*` 无残留；
* 失败输出捕获（stdout+stderr、退出码 3）、256 KiB 截断标志、被信号终止的命令显示 143；
* `-StrictMode` 失败清理本次产物、保留哨兵文件，成功路径无 `.kmk-tmp-*` 残留；
* PTY（30x100）下原生 TUI：`kmk_console_open` 生效、`TIOCGWINSZ` 尺寸正确、边框与 100% 进度显示、成功退出；
* POSIX 自重建成功（重建当前运行的 `kmk`、旧备份清理）以及链接失败时旧镜像回滚可运行。
