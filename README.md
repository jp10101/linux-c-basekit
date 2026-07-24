# linux-c-basekit

`linux-c-basekit` 是一组面向 Linux C 应用开发的轻量基础组件。项目重点不是
“再封装一层系统调用”，而是把面试和工程中最容易写错的边界条件变成明确的
API 契约与可重复测试。

该项目特别适合数据记录、设备采集、网络控制和多线程流水线场景。它只依赖
Linux、C11、pthread 和 CMake。

## 组件

| 模块 | 解决的问题 | 关键语义 |
|---|---|---|
| `io` | 文件短读写、`EINTR`、偏移写 | 返回 errno 错误码，并通过输出参数保留已完成字节数 |
| `net` | TCP 短发送、`SIGPIPE`、异步连接结果 | 自动使用 `MSG_NOSIGNAL`，保留部分发送进度 |
| `frame` | TCP 无消息边界、半包、粘包、恶意长度 | 12 字节网络序帧头，分配前检查最大负载 |
| `queue` | 生产者/消费者、背压、退出竞态 | 有界 FIFO，`while` 等待，单调时钟超时，可关闭并排空 |
| `ring_buffer` | 变长记录、零拷贝读写、尾部回绕 | `reserve/commit`、`acquire/release`，双重 mmap 提供连续视图 |
| `lock_diag` | 偶发死锁、长时间锁竞争、锁顺序反转 | 持有者/等待者上下文、等待图、backtrace、运行时快照 |
| `fd` | 非阻塞、`CLOEXEC`、epoll 注册 | 修改标志时保留已有位，统一 errno 风格 |
| `waker` | 跨线程唤醒 epoll | 非阻塞 `eventfd`，通知可聚合 |
| `safe_size` | `realloc`、缓冲区和对齐计算溢出 | 加法、乘法及 2 的幂对齐检查 |

## 构建和验证

```bash
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug \
  -DLCB_ENABLE_SANITIZERS=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

一键执行 sanitizer、测试、记录流水线示例和 cppcheck：

```bash
./scripts/verify.sh
```

生成只统计生产源码的覆盖率：

```bash
./scripts/coverage.sh
```

可选锁性能基准（Release 构建，默认不参与普通构建）：

```bash
cmake -S . -B build-benchmark -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DLCB_BUILD_BENCHMARKS=ON
cmake --build build-benchmark
./build-benchmark/benchmarks/lock_diag_benchmark 500000 4 5
```

基准会比较无竞争、同锁竞争和独立锁并行场景。测量方法、当前参考结果及适用边界见
[`docs/lock-diagnostics.zh-CN.md`](docs/lock-diagnostics.zh-CN.md)。

## 使用示例

可靠偏移写不会假设一次 `pwrite()` 完成全部数据：

```c
size_t written = 0;
int error = lcb_pwrite_all(fd, buffer, length, file_offset, &written);
if (error != 0) {
    fprintf(stderr, "write stopped at %zu bytes: %s\n",
            written, strerror(error));
}
```

有界队列把“修改条件”和“发通知”放在同一把互斥锁保护下：

```c
lcb_queue_t *queue = NULL;
lcb_queue_create(16, sizeof(record_block_t), &queue);
lcb_queue_push(queue, &block, LCB_WAIT_FOREVER);
lcb_queue_pop(queue, &block, 100);
lcb_queue_close(queue);
lcb_queue_destroy(queue);
```

TCP 接收线程可以把每次 `recv()` 得到的任意长度数据直接交给流式解析器：

```c
size_t consumed = 0;
int error = lcb_frame_parser_feed(parser, recv_buffer, recv_size, &consumed);
```

解析器能处理一帧被拆成多次接收，也能在一次接收中连续交付多帧。帧声明长度
超过配置上限时会在分配内存前返回 `EMSGSIZE`。

变长环形缓冲区采用明确的所有权协议：

```c
lcb_ring_buffer_write_span_t write_span = {0};
lcb_ring_buffer_reserve(ring, max_size, LCB_WAIT_FOREVER, &write_span);
fill_record(write_span.data);
lcb_ring_buffer_commit(ring, actual_size);

lcb_ring_buffer_read_span_t read_span = {0};
lcb_ring_buffer_acquire(ring, LCB_WAIT_FOREVER, &read_span);
consume_record(read_span.data, read_span.data_size);
lcb_ring_buffer_release(ring);
```

生产者申请的最大长度与最终提交长度可以不同。消费者得到的 `data` 在
`release()` 前有效；即使记录跨过环形存储尾部，它仍是一个连续指针，不需要
消费者使用两个 iovec 或执行拼接复制。

底层通过 `memfd_create()` 创建页对齐存储，再把同一组物理页连续映射两次：

```text
虚拟地址:  [ 物理环 0 ... N ][ 物理环 0 ... N ]
                         ^ 跨尾部记录仍位于连续虚拟地址 ^
```

模块还支持非阻塞/超时等待、取消申请、关闭后排空、清空复用、高水位和等待者
统计，以及错误线程提交或回收检测。完整示例：

```bash
./build/examples/ring_buffer_pipeline
```

锁诊断模块在调用点自动记录文件、函数和行号。实际等待环可以选择 fail-fast，
潜在的锁顺序反转只报警而不改变加锁结果：

```c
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
    update_state();
    lcb_diag_mutex_unlock(state_lock);
}
lcb_diag_mutex_destroy(state_lock);
```

它还支持读写锁、运行时线程/持锁快照、长等待回调，以及 GCC/Clang 下的
`LCB_DIAG_MUTEX_GUARD` 作用域自动解锁。完整设计、性能取舍和能力边界见
[`docs/lock-diagnostics.zh-CN.md`](docs/lock-diagnostics.zh-CN.md)。

## 记录流水线示例

`examples/recorder_pipeline.c` 模拟下面的常见数据路径：

```text
模拟 DMA 数据块
      |
      v
有界队列（形成背压）
      |
      v
pwrite_all 写盘 + fdatasync
      |
      v
eventfd 通知 epoll 主循环
```

运行：

```bash
./build/examples/recorder_pipeline recording.bin
```

示例生成 64 个 4 KiB 数据块，并验证完成通知。真实设备项目可以把模拟生产者
替换成驱动中断事件和 `mmap()` 缓冲区描述符；缓冲区归还必须等到实际消费者
不再访问该区域，而不是仅以“收到中断”为依据。

## API 约定

- 除查询函数外，API 返回 `0` 表示成功，返回正的 errno 值表示失败。
- 函数不会把“系统调用返回值”误当成 `errno`；只有返回 `-1` 时才读取 errno。
- 非阻塞 fd 遇到 `EAGAIN` 时立即返回，并通过输出参数告知已经传输的字节数。
- `queue_destroy()` 要求调用方先停止所有仍在使用队列的线程。
- `ring_buffer_destroy()` 前必须停止并 join 所有等待线程，也不能保留活动 span。
- `write()`/`pwrite()` 成功只表示数据被内核接受，不等价于断电后仍然存在。
  需要持久性时应根据协议使用 `fdatasync()`/`fsync()`，并考虑目录元数据。
- `O_DIRECT` 主要改变页缓存路径和对齐约束，不自动提供持久性保证。

更完整的原理和面试讲法见
[`docs/interview-notes.zh-CN.md`](docs/interview-notes.zh-CN.md)。

## 安装与引用

```bash
cmake --install build --prefix /usr/local
```

下游 CMake 项目：

```cmake
find_package(linux-c-basekit CONFIG REQUIRED)
target_link_libraries(your_target PRIVATE lcb::linux_c_basekit)
```

## 质量门槛

- GCC 和 Clang 双编译器
- `-Wall -Wextra -Wpedantic -Wconversion -Wshadow`
- AddressSanitizer + UndefinedBehaviorSanitizer
- Valgrind 和 cppcheck
- 生产源码行覆盖率不低于 80%
- GitHub Actions 自动构建、测试、静态分析和运行集成示例

许可证：MIT。
