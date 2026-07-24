# Linux 用户态锁诊断库

`lock_diag` 面向“偶发、难复现、现场只能看到线程卡住”的用户态并发问题。它不是
一个替代 Helgrind、ThreadSanitizer 或 GDB 的万能工具，而是一组带运行时元数据的
`pthread` 锁封装：问题发生时，程序自身就能回答“谁在等哪把锁、谁持有它、双方
在什么源码位置操作、等待关系是否已经闭环”。

## 1. 适用场景

记录系统里常见的等待关系包括：

- DMA 接收线程持有队列锁，等待写盘状态锁；
- 写盘线程持有状态锁，回调里又尝试获取队列锁；
- 命令线程持有连接锁，等待工作线程退出；
- 工作线程需要同一把连接锁才能完成退出；
- 读写锁长期存在读者，导致配置更新写者饥饿；
- 错误路径提前返回，遗漏解锁；
- 多个模块各自的加锁顺序都合理，组合后却形成 `A -> B -> C -> A`。

只看一次 GDB 堆栈通常只能发现线程停在 `pthread_mutex_lock()`，看不到锁最初在
哪里被持有，也很难还原历史锁顺序。该模块把这些上下文在运行时保留下来。

## 2. 能检测什么

### 实际等待环

线程等待锁时，库建立 `线程 -> 等待锁 -> 持有线程` 的等待图。如果从新等待者
出发能回到自身，就产生 `LCB_LOCK_EVENT_DEADLOCK_CYCLE`：

```text
record-thread --等待--> disk-state --持有者--> command-thread
command-thread --等待--> dma-queue  --持有者--> record-thread
```

`fail_fast_on_deadlock=true` 时，闭环中的最后一次加锁返回 `EDEADLK`。这能让调用
方进入受控故障路径，而不是永久挂住。默认值为 `false`，只报警、不改变原程序
等待语义。

### 潜在锁顺序反转

库会记住成功获取锁时形成的顺序边。例如线程持有 A 时成功获取 B，就记录
`A -> B`。以后另一路代码持有 B 再获取 A，即使当时没有并发、没有真正阻塞，
也会产生 `LCB_LOCK_EVENT_ORDER_INVERSION`。

这类告警比真实死锁更早，但它表示“存在形成环的可能”，不等于本次执行已经
死锁，所以不会让加锁失败。可通过 `detect_lock_order=false` 关闭这部分记录。

### 长时间竞争

无竞争时先走 `trylock` 快速路径。发生竞争后才登记等待关系，并用最长 100 ms
的分段 timed lock 等待。超过 `wait_warning_ms` 后产生
`LCB_LOCK_EVENT_WAIT_LONG`，内容包括：

- 等待线程 ID、线程名、锁名和加锁源码位置；
- 当前所有冲突持有者及其获取锁的位置；
- 已等待毫秒数；
- 可选的等待线程 backtrace。

`wait_report_interval_ms` 控制持续等待时的重复报告周期。将
`wait_warning_ms` 设为 0 可关闭长等待事件。

### API 误用

非持有线程解锁会返回 `EPERM` 并产生 `LCB_LOCK_EVENT_MISUSE`；重复获取同一把
锁返回 `EDEADLK`；仍被持有或仍有等待者时销毁返回 `EBUSY`。互斥锁底层还采用
`PTHREAD_MUTEX_ERRORCHECK`，让错误路径更容易暴露。

## 3. 基本用法

```c
#include "lcb/lock_diag.h"

lcb_lock_diag_config_t config;
lcb_lock_diag_default_config(&config);
config.wait_warning_ms = 100;
config.capture_backtrace = true;
config.fail_fast_on_deadlock = true;
lcb_lock_diag_configure(&config);

lcb_diag_mutex_t *state_lock = NULL;
lcb_diag_mutex_create("recorder-state", &state_lock);

int error = lcb_diag_mutex_lock(state_lock, 500);
if (error == 0) {
    update_recorder_state();
    lcb_diag_mutex_unlock(state_lock);
}

lcb_diag_mutex_destroy(state_lock);
```

`lcb_diag_mutex_lock()` 和 `unlock()` 是宏，会把 `__FILE__`、`__func__` 和
`__LINE__` 传入底层 `_at` API。手工调用 `_at` 时，传入的文件名和函数名指针
必须在锁可能被持有或等待期间保持有效。

### 作用域自动解锁

GCC/Clang 下可使用 cleanup guard：

```c
int update_state(lcb_diag_mutex_t *mutex) {
    LCB_DIAG_MUTEX_GUARD(guard, mutex, LCB_WAIT_FOREVER);
    if (guard.error != 0) {
        return guard.error;
    }

    /* 后续普通 return 也会自动解锁。 */
    return write_state();
}
```

它能覆盖普通作用域退出和提前 `return`，但不能挽救 `_exit()`、进程崩溃、
`longjmp()` 等跳过正常栈清理的路径。

### 读写锁

```c
lcb_diag_rwlock_t *index_lock = NULL;
lcb_diag_rwlock_create("record-index", &index_lock);

lcb_diag_rwlock_read_lock(index_lock, LCB_WAIT_FOREVER);
read_index();
lcb_diag_rwlock_unlock(index_lock);

lcb_diag_rwlock_write_lock(index_lock, 200);
replace_index();
lcb_diag_rwlock_unlock(index_lock);
```

等待图知道“读锁只被写持有者阻塞，写锁被读/写持有者阻塞”，所以一次事件可以
列出多个读持有者。为了让所有权与锁顺序保持唯一，当前封装不允许同一线程递归
获取 mutex，也不允许重复获取同一 rwlock（包括读锁升级为写锁），统一返回
`EDEADLK`。

## 4. 运行时快照

事件适合自动告警；快照适合管理命令、健康检查或 GDB 前的现场采集：

```c
size_t needed = 0;
lcb_lock_diag_snapshot(NULL, 0, &needed);

lcb_lock_thread_snapshot_t *threads =
    calloc(needed, sizeof(*threads));
int error = lcb_lock_diag_snapshot(threads, needed, &needed);
```

每个快照项包含线程正在等待的锁、等待位置、已等待时间，以及最多 8 把当前持有
锁。持锁线程已经退出时 `thread_exited` 会被置位，最后一次获取位置仍被保留；
这类原生 mutex 通常已经无法恢复，应进入受控重启/故障隔离流程。调用期间线程
状态可能继续变化，因此它是诊断快照，不是业务同步屏障。若给定容量不足，函数仍
返回实际需要数量，并返回 `ENOSPC`。

## 5. 回调与 backtrace

默认回调 `lcb_lock_diag_log_event()` 向标准错误输出。自定义回调可把事件写入日志
系统、eventfd 通知管理线程，或累计 Prometheus 指标。回调在库内部注册表锁之外
执行，但仍应保持快速，并避免获取可能参与当前等待环的业务锁。

`capture_backtrace=true` 只在发生竞争时调用 `backtrace()`；默认关闭。要让静态
链接库中的地址更容易解析，最终可执行程序可链接 `-rdynamic`，线上也应保留带
build-id 的未剥离符号文件。符号解析本身只在默认打印回调中发生。

## 6. 性能模型与上线策略

封装会带来可测量开销：每次成功加锁都要更新线程持锁元数据，启用顺序检测时还
要更新全局锁顺序图。因此它不应被宣传为“零开销、永远开启”。

推荐策略：

1. 开发和压力测试版本开启顺序检测与 backtrace；
2. 灰度/现场诊断版本关闭 backtrace，只保留持有者与实际等待环；
3. 对极热且顺序已由设计证明的细粒度锁，关闭顺序检测或继续使用原生锁；
4. 回调只入无锁/有界诊断队列，由独立线程做磁盘和网络 I/O；
5. 用基准测试比较业务真实临界区，而不是只测空锁循环。

发生竞争后才进入定时轮询，所以分段等待不会影响无竞争系统调用路径；但注册表
元数据仍有同步成本。

### 可复现基准

项目提供独立的 Release 基准目标，锁/线程创建、TLS 初始化和线程命名均在计时
区间外；每次 operation 表示一对 lock/unlock 和临界区内一次整数自增：

```bash
cmake -S . -B build-benchmark -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DLCB_BUILD_BENCHMARKS=ON \
  -DLCB_BUILD_EXAMPLES=OFF
cmake --build build-benchmark
./build-benchmark/benchmarks/lock_diag_benchmark 500000 4 5
```

参数依次是每线程迭代次数、线程数和重复次数；程序对每组结果取中位数并校验最终
计数。2026-07-25 在 4 vCPU VMware（Intel Core Ultra 9 185H、GCC 16.1.1）
上的一次结果如下：

| 场景 | pthread ns/对 | lock_diag ns/对 | 相对开销 |
|---|---:|---:|---:|
| 单线程、无竞争 | 12.20 | 80.30 | 6.58x |
| 4 线程竞争同一把锁 | 32.22 | 313.29 | 9.72x |
| 4 线程各自使用独立锁 | 3.28 | 246.59 | 75.07x |

这里的独立锁结果按总吞吐量折算，所以 pthread 可以利用 4 个核心并行；当前诊断
实现仍需通过进程级注册表锁更新持有元数据，导致独立业务锁之间发生额外串行化。
这是明确的伸缩性上限：本版本适合开发、压测、灰度诊断和选择性接入，不适合在
极热细粒度锁上无差别永久替换 pthread。关闭锁顺序检测仍要维护持有者信息，因此
不能消除这项成本。

“order-on”单锁基准只测配置分支，不会产生历史顺序边；评估真实项目时还应使用
实际嵌套层数、临界区长度和竞争比例重新测量。上述数字不是飞腾 ARM64 平台结论，
可直接在目标机运行同一命令得到可比较结果。

## 7. 明确边界

- 只能观察通过本模块创建和操作的锁；原生 `pthread_mutex_t` 不会自动出现。
- 当前覆盖进程内 mutex 与 rwlock，不覆盖内核自旋锁、futex 私有协议、文件锁、
  信号量和 `PTHREAD_PROCESS_SHARED` 跨进程锁。
- 条件变量会原子释放并重新获取 mutex，必须配套专门封装才能保持元数据一致；
  当前版本不暴露 native handle，也暂未提供条件变量 API。
- 锁顺序告警是保守诊断，可能存在业务上互斥条件保证“不可能并发”的情况。
- 事件链最多保存 8 步、backtrace 最多 16 帧；更长关系会设置 truncated 标志。
- fail-fast 只能阻止通过本模块新形成的环，不能修复业务状态，也不能替代统一
  加锁顺序、缩小临界区和禁止持锁执行回调等设计规则。

完整可运行示例：

```bash
./build/examples/lock_diagnostics
```
