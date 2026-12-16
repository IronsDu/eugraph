# 服务配置与 JSON 配置文件设计

> 状态：阶段 0–3 已实现（JSON 配置、优先级、校验、内存预算、Sort/HashJoin/
> DynamicIndexJoin/Distinct/Aggregate spill 已实现；阶段 4 收口待办）。
> 本文内容：`eugraph-server` 的 JSON 配置文件、CLI/环境变量优先级、严格校验，以及
> P10 内存/溢写配置的映射。
> 关联：[server.md](../usage/server.md)、
> [memory-and-spill.md](../../query/engine/execution/memory-and-spill.md)、
> [environment-variables.md](../../reference/environment-variables.md)、
> [loader-design.md](loader-design.md)。

> 阶段 0 已落地 `ServerConfig`、`--config`、JSON 校验、CLI/env/JSON 优先级，以及
> `query.memory` / `query.spill` 字段解析；阶段 1–3 已把 `query.spill.*` 接到
> Sort、HashJoin、DynamicIndexJoin、Distinct 与 Aggregate 的临时文件落盘、状态合并
> 与去重；阶段 4 收口待办。

## 0. 决策摘要

- `eugraph-server` 增加可选的 `--config <path>`，读取 JSON 配置文件。不传 `--config`
  时不读取任何配置文件；内置默认值照常生效。
- **优先级**：显式 CLI 参数 > 环境变量 > JSON 配置文件 > 内置默认值。只有真正传入的
  CLI 参数才覆盖配置；`args.hxx` 的 flag 默认值不能把已加载的配置改回默认。
- 配置文件使用仓库已有的 `nlohmann-json`（vcpkg 已有，不新增第三方依赖），是
  严格 JSON：不支持注释、尾逗号、`include` 或变量展开；允许保留字段 `_comment`
  （字符串或字符串数组）用于自注释。
- v1 覆盖 `eugraph-server` 当前的启动参数，以及 P10 的
  `query.memory` / `query.spill`。loader/shell 的配置不在本次范围；现有其它
  `EUGRAPH_*` 调优变量仍按原方式读取。
- 配置在启动阶段、打开数据库/创建线程/开始监听**之前**加载并校验；文件缺失、
  JSON 语法错误、未知字段、类型/范围错误、版本不支持都会使启动失败，并报告
  完整字段路径。
- **不做**：热加载、配置中心/远程配置、按图独立配置、配置内的环境变量展开。
  修改配置文件后需要重启 server。
- 相对路径规则：**JSON 中的路径相对配置文件所在目录**；CLI/环境变量中的路径相对
  进程当前目录；不展开 `~`。
- P10 的默认预算已定稿：单语句 1 GiB、进程全局 4 GiB、单语句 spill 磁盘峰值
  8 GiB，
  spill 默认开启，默认目录 `<data_dir>/spill`（见
  [memory-and-spill.md](../../query/engine/execution/memory-and-spill.md)）。

## 1. 现状与范围

`eugraph-server` 当前的启动配置集中在
[eugraph_server_main.cpp](../../../src/program/server/eugraph_server_main.cpp) 的
`ServerConfig` 与 `parseArgs()`：参数由 `args.hxx` 解析，WiredTiger cache 等值再
拼成 WT 配置串。运行期调优变量集中在
[env_vars.hpp](../../../src/common/config/env_vars.hpp)，由各模块在启动或语句执行
时读取。仓库没有通用的服务配置文件。

Loader 已有 `--schema <json>`（[loader-design.md](loader-design.md)），那是装载数据
的声明文件，不是服务配置；两者不共享字段或加载入口，避免把数据语义和服务启动
参数混在一个文件里。

本次 v1 的范围：

- 新增服务 JSON 配置文件与 `--config`；覆盖现有 `eugraph-server` 启动参数；
- 承接 P10 的查询内存与 spill 配置（`query.memory` / `query.spill`）；
- 现有 CLI 参数与启动方式保持兼容；不传 `--config` 时不读取文件（P10 预算仍按
  内置默认值生效）；
- 不改变 loader/shell 的启动方式，不把现有所有 `EUGRAPH_*` 变量都迁入 JSON。

## 2. 文件入口与优先级

### 2.1 启动方式

```bash
eugraph-server --config ./eugraph.json
# 或混用：JSON 提供默认值，CLI 覆盖单次启动的参数
eugraph-server --config ./eugraph.json --compute-threads 8 --bolt-port 7688
```

- `--config` 是可选 flag；它的值相对进程当前目录解析。
- v1 不自动搜索默认路径（如 `/etc/eugraph/...` 或当前目录的固定文件名）；没有
  `--config` 就不读取文件，避免升级后因“恰好存在某个文件”改变启动行为。

### 2.2 优先级

```text
内置默认值 < JSON 配置文件 < 环境变量 < 显式 CLI 参数
```

- CLI：`args::ValueFlag::Matched()` 判断是否显式传入；未传的 flag 必须保留
  JSON/env 得到的值。
- 环境变量：P10 新增的 `EUGRAPH_QUERY_MEMORY_BYTES`、
  `EUGRAPH_GLOBAL_QUERY_MEMORY_BYTES`、`EUGRAPH_SPILL_DIR`、
  `EUGRAPH_SPILL_MAX_BYTES`、`EUGRAPH_SPILL_OFF` 在启动时读取；其它已有
  `EUGRAPH_*` 变量的读取点不变。新变量解析失败也按配置错误处理（不能静默回退）。
- JSON 字段未写时使用内置默认值；整段 section 未写时，其字段全部使用默认值。
- `EUGRAPH_SPILL_OFF=1` 只覆盖 `query.spill.enabled` 为关闭；它不是普通布尔
  “强制开启”开关。
- 生效值在启动日志中打印（端口/线程/数据目录/预算/spill 目录等），便于确认优先级
  是否符合预期；不打印文件内容。

### 2.3 解析顺序与失败行为

1. 解析 CLI，取得 `--config` 路径并记录哪些 flag 被显式传入；
2. 读取并校验 JSON（若给了 `--config`）；
3. 读取环境变量覆盖；
4. 应用显式 CLI 覆盖；
5. 执行跨字段/范围校验；
6. 校验通过后才进入 `folly::Init`、`GraphManager::init`、端口监听等有副作用的步骤。

任一步失败都直接退出（非 0），不进入部分初始化。失败消息带文件路径和字段路径，
例如：

```text
eugraph-server: cannot read config '/etc/eugraph/server.json': ...
eugraph-server: invalid config '/etc/eugraph/server.json': query.memory.limit: expected bytes or size string
eugraph-server: invalid config '/etc/eugraph/server.json': server.comput_threads: unknown field
```

## 3. JSON schema（version 1）

### 3.1 示例

下面展示全部 v1 字段及其默认形态；实际文件只需写要改的字段：

```json
{
  "version": 1,
  "server": {
    "data_dir": "./eugraph-data",
    "thrift_port": 9090,
    "bolt_port": 7687,
    "compute_threads": 4,
    "storage_io_threads": 4,
    "thrift_io_threads": 4,
    "bolt_io_threads": 1,
    "wt": {
      "cache_size_mb": 256,
      "evict_threads_max": 4,
      "txn_sync": "fsync"
    },
    "web": {
      "port": 7475,
      "bind": "127.0.0.1",
      "allowed_origins": []
    }
  },
  "query": {
    "memory": {
      "limit": "1GiB",
      "global_limit": "4GiB"
    },
    "spill": {
      "enabled": true,
      "max_bytes_per_query": "8GiB"
    }
  }
}
```

字段说明：

- `version` 必填，值必须为整数 `1`；未来不兼容修改会升版本。
- `_comment` 可在任意 object 上出现，值为字符串或字符串数组，校验时忽略。
- 未列出的字段一律报错；不允许用未知字段“占位”。
- `web.port` 的编译期默认值：启用 Web Console 构建时为 7475，否则为 0；显式配置
  非 0 但构建未启用 Web Console 时沿用现有启动报错。

### 3.2 字段表

| JSON 路径 | 类型 | 默认值 | CLI 覆盖 | 环境变量覆盖 |
|---|---|---|---|---|
| `server.data_dir` | path | `./eugraph-data` | `--data-dir` / `-d` | — |
| `server.thrift_port` | integer | 9090 | `--thrift-port` | — |
| `server.bolt_port` | integer | 7687 | `--bolt-port` | — |
| `server.compute_threads` | integer | 4 | `--compute-threads` | — |
| `server.storage_io_threads` | integer | 4 | `--storage-io-threads` | — |
| `server.thrift_io_threads` | integer | 4 | `--thrift-io-threads` | — |
| `server.bolt_io_threads` | integer | 1 | `--bolt-io-threads` | — |
| `server.wt.cache_size_mb` | integer | 256 | `--wt-cache-size-mb` | — |
| `server.wt.evict_threads_max` | integer | 4 | `--wt-evict-threads-max` | — |
| `server.wt.txn_sync` | `"fsync"` / `"none"` | `"fsync"` | `--wt-txn-sync` | — |
| `server.web.port` | integer | 7475 / 0 | `--web-port` | — |
| `server.web.bind` | string | `"127.0.0.1"` | `--web-bind` | — |
| `server.web.allowed_origins` | string[] | `[]` | `--web-allowed-origin`（可重复） | — |
| `query.memory.limit` | size | `"1GiB"` | —（v1 不加 CLI flag） | `EUGRAPH_QUERY_MEMORY_BYTES` |
| `query.memory.global_limit` | size | `"4GiB"` | — | `EUGRAPH_GLOBAL_QUERY_MEMORY_BYTES` |
| `query.spill.enabled` | boolean | `true` | — | `EUGRAPH_SPILL_OFF=1` 禁用 |
| `query.spill.dir` | path | `<data_dir>/spill` | — | `EUGRAPH_SPILL_DIR` |
| `query.spill.max_bytes_per_query` | size | `"8GiB"` | — | `EUGRAPH_SPILL_MAX_BYTES` |

### 3.3 size 类型

- JSON 非负整数：按字节解释；
- 字符串：`B` / `KiB` / `MiB` / `GiB` / `TiB` 二进制后缀，例如 `"1GiB"`；
  不接受 `KB`/`MB`/`GB`，避免十进制/二进制歧义；
- 新预算环境变量使用同一 size 语法；
- `0`（整数或 `"0B"`）表示“该维度不设上限”，用于回滚/诊断，默认值均非 0。

### 3.4 相对路径

- JSON 中的 `server.data_dir`、`query.spill.dir` 相对配置文件所在目录解析；
- CLI/环境变量中的 `--data-dir`、`EUGRAPH_SPILL_DIR` 相对进程当前目录解析；
- 未设置 `query.spill.dir` 时，默认值为“生效的 data_dir 下的 `spill/`”；
- `--data-dir` 覆盖 JSON 时，默认 spill 目录使用覆盖后的 data_dir；
- 不展开 `~`、`$VAR` 或通配符，写错就是启动失败。

### 3.5 校验规则

- 端口为整数，按现有语义检查范围；`bolt_port` / `web.port` 的 0 表示禁用，
  `thrift_port` 不静默接受非法端口；
- 线程/WT 参数沿用已有正整数检查；`wt.txn_sync` 只允许 `fsync`/`none`；
- `web.port > 0` 且 `bolt_port == 0` 时保持现有行为：记录警告并禁用 Web Console；
- `query.memory.*`、`query.spill.max_bytes_per_query` 允许 0；负值/浮点/布尔当
  size 使用时报错；
- 所有错误一次启动内尽量收集后统一报告（或至少报告首个错误并带完整路径），
  不允许“跳过坏字段继续启动”。

## 4. 与 P10 内存/溢写配置的关系

- `query.memory.limit`、`query.memory.global_limit`、`query.spill.*` 是
  `MemoryTracker` / spill 的启动配置；语义、错误信息和观测见
  [memory-and-spill.md](../../query/engine/execution/memory-and-spill.md)。
- 默认值即上表的 `1GiB` / `4GiB` / `8GiB` / `enabled=true`；不传 `--config`
  也会使用这些默认值。
- 关闭 `query.spill.enabled`（或 `EUGRAPH_SPILL_OFF=1`）只关闭落盘，不关闭预算：
  超预算改为 `MemoryLimitExceeded`，用于排查 spill 正确性和 IO 问题。
- `query.spill.max_bytes_per_query` 是单语句同时存在的 spill 临时文件字节峰值
  （磁盘占用），不是累计写入量；累计写入/读取只作为 PROFILE 统计。
- 这些配置在启动时冻结并传入 `GraphManager` / `QueryExecutor`；不支持运行中修改。
- 服务启动时清理 `query.spill.dir` 下遗留的 `q-*` 真实目录（不跟随 symlink、不删除
  其他文件）；清理失败记录告警但不阻止启动，后续 spill 仍按运行期 IO/配额错误处理。
- `EUGRAPH_QUERY_MEMORY_BYTES` / `EUGRAPH_GLOBAL_QUERY_MEMORY_BYTES` /
  `EUGRAPH_SPILL_DIR` / `EUGRAPH_SPILL_MAX_BYTES` / `EUGRAPH_SPILL_OFF` 已接入
  `server_config.cpp` 的启动读取，并同步到
  [environment-variables.md](../../reference/environment-variables.md)；服务使用文档
  [server.md](../usage/server.md) 已补充 `--config` 和示例。

## 5. 归属与实现

- `ServerConfig`、默认值、JSON schema、CLI/env 合并已从 `eugraph_server_main.cpp`
  拆到 `src/program/server/server_config.hpp` 与 `server_config.cpp`
  （`eugraph_server_config` 静态库），
  解析和校验可以在不启动服务端的 `server_config_tests` 中覆盖。
- JSON 读取、严格字段遍历、size 解析目前是 `server_config.cpp` 内部的静态 helper；
  等 loader/shell 需要复用时再抽出通用模块，不为了未来使用提前增加公共接口。
- `eugraph_server_config` 链接已存在的 `nlohmann_json::nlohmann_json`
  （仓库现有依赖；不是新增第三方）。
- `main` 只保留：解析 CLI / 读取配置 / 校验 / 打印生效值 / 调用 `GraphManager`。
  配置校验发生在打开数据库、创建 `GraphManager`、创建线程池和监听端口之前。
- 错误统一走 `spdlog::error` 并返回非 0；不把整个配置文件内容写进错误消息。

## 6. 测试矩阵

- 无 `--config`：等价于现有 CLI 默认值；P10 预算按内置默认值生效；
- 最小配置（只写 `query.memory.limit`）与完整配置；
- 优先级：JSON 值被环境变量覆盖、再被显式 CLI 覆盖；未显式传的 CLI 不覆盖 JSON；
- `size`：整数、`"1GiB"`、`0`、非法单位/负数/浮点/布尔；
- 路径：相对配置目录、相对进程 CWD、默认 spill 目录跟随覆盖后的 data_dir、不展开 `~`；
- 错误：缺文件、非法 JSON、根不是 object、缺/错 `version`、未知顶层/嵌套字段、
  类型错误、枚举错误、端口/线程越界；
- 有副作用的路径：配置错误时 `GraphManager::init` 不被调用、端口未监听；
- 环境变量：新预算变量的合法性、`EUGRAPH_SPILL_OFF=1` 只影响 spill、旧变量行为不变；
- `--config`/CLI 帮助文本、启动日志的有效值（不泄露文件内容）。

## 7. 已采用的实现取舍

1. v1 覆盖全部 `eugraph-server` 启动参数，并承接 P10 内存/spill 配置字段；
2. `version` 必填为 1，允许 `_comment`（字符串或字符串数组）；
3. 只接受显式 `--config`，不自动搜索默认配置文件位置；
4. JSON 中的相对路径相对配置文件目录解析，CLI/env 路径相对进程当前目录；
5. P10 预算项 v1 只通过 JSON/env 配置，不新增 CLI flags（现有 server flag 仍可覆盖
   JSON 中对应字段）；
6. 阶段 1–3 已实现 Sort、HashJoin、DynamicIndexJoin、Distinct 与 Aggregate 的
   spill；`query.spill.*` 对这些算子均已生效。阶段 4 的收口项（包括是否增加进程级
   spill 总配额）仍待确认。
