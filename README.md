
# SQL 数据库实验

基于 CMU BusTub 的数据库实验源码，包含实验一（缓冲池管理）和实验二（B+ 树索引）。

**本机实测 45/45 项通过**，其中实验一 29 项、实验二 16 项。以下图片展示 2026 年 12 月 14 日在 WSL2 / Ubuntu 22.04.5 下的运行输出。

## 一、实验内容

本实验主要完成数据库缓冲池管理相关的三个核心模块：

- **可扩展哈希表（Extendible Hash Table）**：实现键值存储、查询、删除、动态桶分裂与目录扩展。
- **LRU-K 页面替换器（LRU-K Replacer）**：根据页面访问历史和后向 K 距离确定缓存淘汰顺序。
- **缓冲池管理器（Buffer Pool Manager Instance）**：实现页面创建、获取、释放、删除、脏页写回及缓存替换。

三个模块共同构成数据库缓冲池管理的基础。

## 二、实验一与实验二运行结果

测试使用 Clang 14、CMake 3.22.1、C++17 和 GoogleTest，构建模式为 Debug + AddressSanitizer。

### 2.1 实验一 · 缓冲池管理（29/29）

#### 可扩展哈希表（12/12）

![可扩展哈希表（12/12）运行输出](docs/screenshots/extendible_hash_table.png)

#### LRU-K 页面替换器（4/4）

![LRU-K 页面替换器（4/4）运行输出](docs/screenshots/lru_k_replacer.png)

#### 缓冲池管理器（13/13）

![缓冲池管理器（13/13）运行输出](docs/screenshots/buffer_pool_manager_instance.png)

### 2.2 实验二 · B+ 树索引（16/16）

#### 插入、点查与重插（3/3）

插入测试将 9,999 个键打乱后插入，逐个查询，全部删除后再次插入并核对 RID。

![插入、点查与重插（3/3）运行输出](docs/screenshots/b_plus_tree_insert.png)

#### 顺序扩容、跨页扫描与异常恢复（5/5）

规模测试中的 `FailedSplitCanBeRetried` 主动耗尽可用缓冲帧。日志中的 `Out of Memory` 是预期异常，测试确认根页未变，释放缓冲帧后重试成功。

![顺序扩容、跨页扫描与异常恢复（5/5）运行输出](docs/screenshots/b_plus_tree_sequential_scale.png)

#### 删除与合并（2/2）

两项删除用例默认禁用，本次按 `p2_test.sh` 的要求显式启用，均已通过。

![删除与合并（2/2）运行输出](docs/screenshots/b_plus_tree_delete.png)

#### 并发插入、删除与混合操作（5/5）

![并发插入、删除与混合操作（5/5）运行输出](docs/screenshots/b_plus_tree_concurrent.png)

#### 并发争用基准（1/1）

争用基准只执行第一项，输出中标为禁用的第二项不计入总数。争用基准两轮普通访问用时分别为 4478、4423 ms，加全局锁后分别为 1339、1322 ms。普通访问总耗时为加全局锁的 3.34498 倍。该比值只反映本机本次运行。

![并发争用基准（1/1）运行输出](docs/screenshots/b_plus_tree_contention.png)

### 2.3 实验二 · 静态检查与打包

#### 静态代码检查

`check-clang-tidy-p2` 检查通过。

![静态代码检查运行输出](docs/screenshots/check-clang-tidy-p2.png)

#### 源码打包

`submit-p2` 生成 `project2-submission.zip`，包含 18 个源码文件。

![源码打包运行输出](docs/screenshots/submit-p2.png)

## 三、构建与测试

### 3.1 环境依赖

原开发环境为 WSL2 / Ubuntu 22.04，使用 Clang 14、CMake 和 Python 3。

首次运行需安装项目依赖，可参考：

`build_support/packages.sh`

### 3.2 编译项目

在项目根目录执行：

```bash
bash ./build_experiment.sh --target extendible_hash_table_test lru_k_replacer_test buffer_pool_manager_instance_test
```

构建脚本采用 Debug 模式、AddressSanitizer 和 4 个并行编译任务。

### 3.3 运行单元测试

**可扩展哈希表：**

```bash
./build/test/extendible_hash_table_test --gtest_also_run_disabled_tests
```

**LRU-K 页面替换器：**

```bash
./build/test/lru_k_replacer_test --gtest_also_run_disabled_tests
```

**缓冲池管理器：**

```bash
./build/test/buffer_pool_manager_instance_test --gtest_also_run_disabled_tests
```

### 3.4 静态代码检查

执行实验一专用的 clang-tidy 检查：

```bash
cmake --build build --target check-clang-tidy-p1
```

仓库原有记录显示该检查已通过。

## 四、核心实现说明

### 4.1 可扩展哈希表

采用全局深度与局部深度管理哈希目录，通过桶分裂与目录扩展动态调整存储容量，并使用互斥锁保护并发访问。

核心文件：

`src/container/hash/extendible_hash_table.cpp`

### 4.2 LRU-K 页面替换器

维护页面最近 K 次访问的时间戳，根据后向 K 距离选择淘汰对象，并区分可淘汰与不可淘汰的页面。

核心文件：

`src/buffer/lru_k_replacer.cpp`

### 4.3 缓冲池管理器

通过哈希表管理页面与内存帧的映射关系，结合 LRU-K 替换策略，实现页面分配、磁盘读取、引用计数管理及脏页写回。

核心文件：

`src/buffer/buffer_pool_manager_instance.cpp`

## 五、仓库内容

本仓库包含 BusTub 项目源码、测试程序、第三方依赖及构建脚本。

- `src/`：数据库系统核心源码
- `test/`：单元测试代码
- `third_party/`：第三方依赖
- `build_support/`：构建辅助工具
- `docs/screenshots/`：实验运行结果截图
- `build_experiment.sh`：实验构建脚本

编译产物、本机编辑器配置、教程 PDF 及单独提供的参考代码未上传。

保留上游项目的 `LICENSE` 及源码版权声明。

## 六、完成情况

仓库原记录显示，BusTub Project 1 和 Project 2 已完成。在 WSL2 / Ubuntu 22.04、Clang 14 和 Debug + AddressSanitizer 环境下，Project 1 的 29 项回归测试与 Project 2 的 16 项测试均通过。

## 七、实验二 B+ 树索引

- 通过 Project 1 的缓冲池管理器分配和获取内部页、叶子页，根页变化写入索引头页。
- 支持唯一键的插入、点查和删除。插入时分裂满页，删除后借位或合并，并在需要时收缩根。
- `Begin(key)` 从首个大于等于给定键的条目开始扫描。扫描按键递增，并通过叶子页链接跨页。
- 点查和写入采用逐页闩锁。写入在安全节点释放祖先闩锁，扫描跨页遇到争用时释放当前闩锁后重新定位。

在 WSL2 / Ubuntu 22.04 上执行以下命令构建并运行实验二测试。脚本包含顺序与规模测试、默认跳过的删除用例、并发读写与扫描测试以及并发争用基准。

```bash
bash ./p2_test.sh
cmake --build build --target check-clang-tidy-p2
cmake --build build --target submit-p2
```

在 Windows 下双击 `run_wsl.cmd` 可重新构建并运行两组测试。复测输出保存在 `docs/results-rerun/`，本次原始记录保存在 `docs/results-wsl/`。
