# 构建与运行指南

> 状态：当前。最后核验：2026-12-13，main `07c82af9`。


## 1. 前置条件

- C++20 编译器（GCC 13+ / Clang 15+）
- CMake 3.25+
- Git

## 2. 获取代码

```bash
git clone --recurse-submodules <repo-url>
# 如果已克隆但未初始化子模块：
git submodule update --init --recursive
```

项目使用两个 git submodule：
- `vcpkg/` — 依赖管理（C++ 包管理器）
- `third_party/wiredtiger/` — WiredTiger 存储引擎（mongodb-8.2.7 分支）

## 3. 构建

所有构建均使用项目自带的 vcpkg 子模块，无需单独安装 vcpkg。

### 3.1 首次引导 vcpkg

```bash
./vcpkg/bootstrap-vcpkg.sh
```

### 3.2 使用 CMake Presets（推荐）

项目在 `CMakePresets.json` 中预配置了以下 presets：

| Preset | 说明 |
|--------|------|
| `debug` | Debug 构建（开发调试） |
| `release` | Release 构建 |
| `relwithdebinfo` | Release with Debug Info |
| `coverage` | Debug + 代码覆盖率（gcovr） |
| `clang-debug` | Clang Debug |
| `clang-release` | Clang Release |

```bash
# 配置 + 构建（以 release 为例）
cmake --preset=release
cmake --build --preset=release

# 其他 preset 同理
cmake --preset=debug
cmake --build --preset=debug
```

所有 preset 自动使用 `${sourceDir}/vcpkg/scripts/buildsystems/vcpkg.cmake` 作为 toolchain，无需手动指定。

### 3.3 构建期默认存储调度模式

`-DEUGRAPH_STORAGE_DISPATCH_MODE=same|pool|inline`（默认 `same`）选择数据操作存储调用的落点，
运行时可被 `EUGRAPH_IO_MODE` 覆盖；语义、容量与实测见
[server 使用指南 §存储调度模式](../program/usage/server.md)。`BEGIN/COMMIT/ROLLBACK` 不受该选项影响，
始终使用 storage IO 池（commit 的 fsync 不能占用查询 slot）。

### 3.4 手动 CMake 配置

如果不使用 preset：

```bash
cmake -B build -S . \
  -DCMAKE_TOOLCHAIN_FILE=./vcpkg/scripts/buildsystems/vcpkg.cmake \
  -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

### 3.5 内存分配器（默认 tcmalloc）

Release/Debug 构建默认链接 **tcmalloc（gperftools）** 作为进程分配器（CMake 选项
`EUGRAPH_WITH_TCMALLOC`，默认 `ON`）：并发查询执行是分配密集的，glibc malloc 在低并发下
就吃掉可观的吞吐。它是**链接期替换**，不改任何代码，适用于 server / shell / loader / 测试二进制。

- 依赖：系统安装 gperftools（RHEL 系 `gperftools-libs`，Debian/Ubuntu
  `libtcmalloc-minimal4`）；CMake 用 `find_library(NAMES tcmalloc_minimal tcmalloc)` 定位。
- 找不到时**只告警并继续**（不带 tcmalloc 构建），本地无该库、或 CI 镜像未装时不会卡构建；
  要显式关闭：`-DEUGRAPH_WITH_TCMALLOC=OFF`。
- **Sanitizer 构建自动禁用**：`-fsanitize=...` 出现在 `CMAKE_CXX_FLAGS` / `CMAKE_C_FLAGS` /
  `CMAKE_EXE_LINKER_FLAGS` / `CMAKE_MODULE_LINKER_FLAGS` 时不链接 tcmalloc（ASan 自己接管
  malloc/free，不能覆盖）。
- 验证是否生效：`ldd build/release/eugraph-server | grep tcmalloc`，或
  `LD_DEBUG=bindings ./build/release/eugraph-server --help 2>&1 | grep "symbol .malloc."`
  应显示绑定到 `libtcmalloc_minimal`。

实测（SF1、官方 LDBC driver、complex-only 只读混合、同机同轮、2 线程）：
**2.77 → 2.89–3.00 op/s（约 +4~8%）**；Python c7 单查询 2 客户端 **237.9 → 259.8 qps（+9%）**，
4 线程下收益随并发升高（与分配器竞争一致），但远小于“去掉 compute→IO hop”的收益
（并发扩展的完整分析见 `perf/concurrency-diagnostics` 分支的 benchmark 文档）。

### 3.6 macOS（arm64）

macOS 支持是**增量路径**：Linux 继续使用原有 `ports/` overlay 与默认 triplet，行为不变；
macOS 使用 `macos-debug` / `macos-release` preset，额外叠加 `ports/macos/` overlay 与
`arm64-osx` triplet。

前置条件：Apple Silicon（arm64）+ Xcode Command Line Tools、CMake 3.25+、Python 3。
不需要 Rosetta；不支持在 Intel Mac 上构建。

```bash
cmake --preset=macos-debug
cmake --build --preset=macos-debug -j 4
ctest --preset=macos-debug --output-on-failure
```

`ports/macos/` 只包含 macOS 需要的端口差异（vcpkg 同名覆盖层**先列出的目录优先**，因此 preset 里
`ports/macos` 排在 `ports` 之前）：

- `fbthrift`：去掉 baseline 端口的 `supports: x64 & static` 架构限制（arm64 可正常构建，仍要求静态库）。
- `folly`：Apple libc++ 不声明 `__sanitizer_annotate_contiguous_container`（即使 ASan 构建也没有），
  而 folly 用 `#ifndef _LIBCPP_HAS_NO_ASAN` 守卫该 ASan 提示调用；补丁在 Apple 上跳过它。
- `folly` / `fbthrift` / `fizz` / `wangle` / `mvfst`：用 `-DCMAKE_CXX_STANDARD=20` 构建。
  vcpkg 端口默认用 C++17，会把 folly/fbthrift 的协程实现编掉（`FOLLY_HAS_COROUTINES=0`），
  而 eugraph 以 C++20 使用 `folly::coro`，会链接不到 `folly::coro::Baton` / `Mutex` 等符号。

平台差异（只在新平台生效，Linux 路径逐字保留）：

- NUMA 绑定是 Linux 专用（sysfs + `pthread_setaffinity_np`）；macOS 上 `bindCurrentThreadToNode`
  返回 false，按未绑定运行。
- macOS 的 pthread 默认线程栈只有 512 KiB（且没有 glibc 的 `pthread_setattr_default_np`）；
  查询/IO 线程池改用 `LargeStackThreadFactory` 以 32 MiB 栈创建线程，与 Linux 上
  `raiseThreadStackLimit` 的目标一致，避免深计划（如 TCK 大 CREATE）栈溢出。
- 命名时区偏移改用 CoreFoundation 的系统 tzdata：Apple libc++ 没有 C++20
  `std::chrono::locate_zone`（`__cpp_lib_chrono` 为 201611）。
- WiredTiger 显式 `-DENABLE_PYTHON=OFF`（只用其 C 静态库；Homebrew Python 带 dev 组件时
  WT 会默认启用 Python 绑定并要求 SWIG）。
- 测试启动脚本在缺少 util-linux `setsid` 时回退普通后台启动；TCK 链接用 `-force_load`
  代替 GNU ld 的 `--start-group`；构建补丁脚本用 CMake 而非 GNU/BSD 方言不同的 `sed`。

## 4. Sanitizer 构建

### 4.1 AddressSanitizer (ASan)

```bash
cmake -B build-asan -S . \
  -DCMAKE_TOOLCHAIN_FILE=./vcpkg/scripts/buildsystems/vcpkg.cmake \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address -fno-omit-frame-pointer -g" \
  -DCMAKE_C_FLAGS="-fsanitize=address -fno-omit-frame-pointer -g" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address" \
  -DCMAKE_MODULE_LINKER_FLAGS="-fsanitize=address"
cmake --build build-asan

# 运行测试
cd build-asan && ctest --output-on-failure
```

环境变量建议：
```bash
export ASAN_OPTIONS="detect_leaks=1:halt_on_error=1"
```

### 4.2 UndefinedBehaviorSanitizer (UBSan)

```bash
cmake -B build-ubsan -S . \
  -DCMAKE_TOOLCHAIN_FILE=./vcpkg/scripts/buildsystems/vcpkg.cmake \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=undefined -g" \
  -DCMAKE_C_FLAGS="-fsanitize=undefined -g" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=undefined" \
  -DCMAKE_MODULE_LINKER_FLAGS="-fsanitize=undefined"
cmake --build build-ubsan

# 运行测试
cd build-ubsan && ctest --output-on-failure
```

环境变量建议：
```bash
export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1"
```

## 5. 运行测试

### 5.1 使用 CMake Presets

```bash
# 运行全部测试（对应 preset）
ctest --preset=release --verbose
ctest --preset=debug --verbose
```

### 5.2 手动运行单个测试

```bash
./build/release/eugraph_tests          # 图存储层测试
./build/release/metadata_tests          # 元数据服务测试
./build/release/query_executor_tests    # 查询执行器测试
./build/release/cypher_parser_tests     # Cypher 解析器测试
./build/release/logical_plan_tests      # 逻辑计划测试
./build/release/index_tests             # 二级索引测试
./build/release/loader_tests            # CSV Loader 测试
```

## 6. 启动服务

详细使用说明见 [program/usage/](../program/usage/)。

```bash
# 服务端
./build/release/eugraph-server -d /path/to/data

# 客户端 Shell
./build/release/eugraph-shell --host ::1 --port 9090

# CSV 批量导入
./build/release/eugraph-loader --data-dir /path/to/csv --host 127.0.0.1 --port 9090
```

## 7. Thrift 代码生成

当修改了 `proto/eugraph.thrift` 后，需要重新生成 C++ 代码。

### 生成命令

```bash
# thrift1 编译器位置（由 vcpkg fbthrift 包安装）
THRIFT1=./vcpkg/packages/fbthrift_x64-linux/tools/fbthrift/thrift1

# 生成到 src/service/thrift/gen-cpp2/
# :include_prefix=./service/thrift 让生成代码内部互相引用时使用
# "./service/thrift/gen-cpp2/..." 路径，与物理路径一致，直接通过 src/
# 这条标准 include 路径就能解析。应用代码则用 #include "service/thrift/gen-cpp2/..."。
# 不加这个选项的话，thrift1 会用输入路径的目录部分（"proto/"）作为前缀，
# 生成出 "proto/gen-cpp2/..." 这种与物理路径不一致的写法。
$THRIFT1 --gen mstch_cpp2:include_prefix=./service/thrift -o src/service/thrift/ proto/eugraph.thrift
```

### 验证

```bash
# 检查生成的 include 路径没有 proto/ 前缀
grep -r '"/gen-cpp2/\|"proto/gen-cpp2/' src/service/thrift/gen-cpp2/ && echo "ERROR: include 路径异常" || echo "OK"
```

## 8. ANTLR 代码生成

Cypher 解析器的 ANTLR4 生成代码（`src/query/parser/generated/grammar/Cypher*.{h,cpp}`）预生成后提交仓库，CMake 编译时直接使用，不依赖 Java/JAR。

修改 `grammar/CypherLexer.g4` 或 `grammar/CypherParser.g4` 后需要重新生成：

```bash
./scripts/gen-grammar.sh
```

### 关键细节

脚本内部做了两件容易踩坑的事：

1. **`cd grammar/` + 裸文件名输入** — 让 ANTLR 在生成的 `// Generated from <name>.g4` 注释里只写裸文件名，不带任何路径前缀。如果传 `grammar/CypherLexer.g4` 或绝对路径，注释里就会出现 `"grammar/CypherLexer.g4"` 或 `"/home/user/.../CypherLexer.g4"`。
2. **生成 parser 时 `-lib` 指向输出目录** — 让 ANTLR 找到上一步生成的 `CypherLexer.tokens`。没有 `-lib` 的话，ANTLR 会把 lexer 里已定义的 `EXPLAIN`、`COLONCOLON` 当成"隐式定义"追加到 parser token 表末尾，导致后续所有 token ID 错位（肉眼难发现，但会破坏序列化兼容性）。

### 验证

```bash
# 注释里不应出现路径前缀
grep "^// Generated from" src/query/parser/generated/grammar/Cypher*.{h,cpp}
# 期望输出（每文件一行）：
#   // Generated from CypherLexer.g4 by ANTLR 4.13.2
#   // Generated from CypherParser.g4 by ANTLR 4.13.2
```

脚本是幂等的，重复运行不应产生 diff。

## 9. 代码格式化

```bash
# 检查格式（不修改）
./scripts/check-format.sh

# 自动格式化
./scripts/check-format.sh --fix
```

要求 clang-format v18。脚本支持通过 Docker 容器运行（本地无 clang-format 18 时自动使用容器）。

## 10. CI

项目使用 GitHub Actions，配置在 `.github/workflows/`：

- **ci.yml** — 唯一的工作流，7 个作业：`build-gcc`（Release 构建）、`coverage`、`build-clang`、
  `format-check`、`asan`（跑测试）、`ubsan`（跑测试）、`static-analysis`（clang-tidy）

### 10.1 vcpkg 依赖缓存

需要安装依赖的 6 个作业（`build-gcc` / `coverage` / `build-clang` / `asan` / `ubsan` /
`static-analysis`）各自用 `actions/cache` 缓存 **vcpkg 二进制包缓存**（`~/.cache/vcpkg/archives`，约 1GB）：

- 缓存的是**已编译好的依赖包**，命中时 vcpkg 直接按 ABI 解包，不再源码重建（这是 CI 耗时的大头）。
- **不缓存 vcpkg 工具目录**：它由 `actions/checkout` 的 submodule 提供（固定在 `2cf2bcc`），
  而其下的 `buildtrees/`、`packages/`、`downloads/` 单次可达数 GB，会把仓库 10GB 的缓存总额度挤爆，
  连带淘汰 ccache、TCK 基线等条目。
- 每个作业使用独立 key（`<os>-vcpkg-archives-<job>-<vcpkg.json 哈希>`），因为 triplet、overlay ports
  不同时包的 ABI 哈希不同；同时配置 `restore-keys` 前缀兜底，主键 miss（PR 关闭后 GitHub 会删除该 PR
  作用域的缓存、或 `vcpkg.json` 变更）时回退到最近条目，vcpkg 会按 ABI 校验，回退只会部分复用、不会用错包。
- key 前缀带 `archives`：GitHub 的缓存条目按 key 不可变，命中同名 key 时不会再保存。改变缓存内容范围
  （如从"vcpkg 工具目录"改为"只缓存 archives"）必须同时改 key，否则旧的、不含 archives 的条目会一直
  挡住新条目的写入。
- 不要设置 `VCPKG_BINARY_SOURCES`：固定版本的 vcpkg 已移除 `x-gha` 后端，
  写 `clear;x-gha,readwrite` 会连带清掉默认的 files 缓存源，等于禁用全部缓存。
- **不要引入 `lukka/run-vcpkg` 之类的 vcpkg 安装类 action**：它们会把 vcpkg 的二进制缓存接管到
  GitHub Actions 的 `x-gha` 后端（该后端在固定版本里已被移除），结果是依赖包从不写入
  `~/.cache/vcpkg/archives`，`actions/cache` 无内容可存，作业每次全量源码重建依赖，
  而 post 阶段只会报一句 `Path Validation Error: Path(s) ... do not exist`。
  六个作业统一为：`Cache vcpkg packages` → `Bootstrap vcpkg`（就地 `vcpkg/bootstrap-vcpkg.sh`，
  工具目录由 submodule 提供）→ 安装依赖（`cmake --preset=...` 隐式安装，或 build-clang 的显式安装）。
- 每个作业在依赖安装之后都有一步 `Verify vcpkg binary cache` 作为判据：缓存目录不存在或为空时直接
  失败。历史上这个问题是"静默"的——CI 只是变慢，没有任何报错，所以必须有显式断言。
- **key 前缀不得与其它作业的 key 构成前缀关系**：`restore-keys` 是按前缀匹配的。曾经 `build-clang`
  用的是 `…-vcpkg-archives-clang-`，而它是 `…-vcpkg-archives-clang-tidy-` 的前缀，于是该作业主键
  miss 时回退拿到了 `static-analysis` 的 `x64-linux-release` 条目（ABI 不同、一个包都用不上），
  作业结束时这份借来的内容又被原样存成它自己的条目；此后同名 key 精确命中错误内容，且因为 key 不可变
  再也写不进正确内容，该作业长期全量源码重建。现各作业分别使用互不为前缀的段名（`gcc-x64-linux` /
  `coverage` / `clangrel` / `asanclang` / `ubsan` / `clang-tidy-x64-linux-release`）。
- `build-clang` 与 `asan` 均使用纯 Clang overlay triplet `triplets/x64-linux-clang-release.cmake`
  （`--triplet x64-linux-clang-release --overlay-triplets=triplets --overlay-ports=ports`）：
  1. `folly` / `fizz` / `wangle` / `mvfst` / `fbthrift` 端口显式 `-DCMAKE_CXX_STANDARD=20`，确保 Clang
     编译出 `FOLLY_HAS_COROUTINES=1` 协程符号；
  2. 不能混用“GCC 编 vcpkg + Clang 编 EuGraph”——两者对 `virtual thunk` 的 COMDAT group 布局不同，
     链接时会丢弃 `folly::DefaultKeepAliveExecutor::keepAliveAcquire` 的 virtual thunk，导致
     `ThriftServer` 启动即 `SIGSEGV (0x0)`；
  3. triplet 与 Clang 构建命令统一传递 `-fsized-deallocation`（Clang < 19 默认关闭，而 `fbthrift`
     的 `async` 目标导出 `PUBLIC -fsized-deallocation`），避免 `folly::allocateOverAligned` /
     `deallocateOverAligned`（`F14NodeMap`）出现 32B/24B 的 `new-delete-type-mismatch`；
  4. `asan` 采用 Clang 而非 GCC：GCC 13/14/16 在 `-O2 -fsanitize=address` 下会破坏 C++20 协程
     symmetric transfer 尾调用（生成 `call *(%rdi)` 而非 `jmp *(%rdi)`），导致 libasan `StackDepot`
     在 TCK 期间组合爆炸（#464）。
