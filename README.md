# 自动击弦台换谱服务（hammer-rig scorebook）

给编曲师的换谱决策服务：提交循环谱（或只改一锤速度），返回**周期稳态下每锤落下前的接触弦速**，标出**漏音**（锤速不足以追上弦速）。有漏音则保留原谱，否则换谱。谱可读回。

---

## 1. 物理模型（与题面逐条对应）

| 题面要求 | 实现 | 位置 |
|---|---|---|
| 1 米均匀弦、两端固定 | `u(0,t)=u(1,t)=0`，`L=1 m` | `PhysicsParams.length` |
| 一维波动方程，波速 200 m/s | 本征频率 `ω_n = nπc/L`，`c=200` | `make_basis` |
| 阻尼加速度为弦速的 −2 倍（SI） | `u_tt + 2·u_t = c²u_xx`，`γ=1` | `PhysicsParams.damping=2` |
| 向下为正 | 速度正号即向下 | 全流程 |
| 接触弦速取 0.15–0.25 m 段对称三角形加权均值 | 三角权重 `w`（0.15 升到 0.2，再降到 0.25），读数 `C_n = √2·∫w·sin(nπx)/∫w` | `ModeBasis.readout` |
| 锤速更大时该段弦速按**同一权重**瞬增，使均值达到锤速 | 冲击模态 `B_n` 按同一 `w` 投影，且归一化使加权均值恰好跳 `d = V − cv` | `ModeBasis.impulse` |
| 否则漏音，弦速不变 | `missed = !(V > cv)`，状态不修改 | `analyze` / `analyze_by_marching` |
| 周期稳态、每锤落下前的接触弦速 | 用格林函数求周期稳态（见下） | `green_matrix` + LCP |
| 每 202 ms 一轮，0 与 102 ms 各 1 m/s | 参考用例，应得 `0.9048, −0.8014` | 验收脚本 |
| 末锤改 1.5 m/s，应得 `1.3573, −1.0877`，首锤漏音 | 参考用例 2 | 验收脚本 |

### 求解思路

模态展开 `u(x,t)=Σ q_n(t)·√2·sin(nπx)`。每个模态满足受迫阻尼振子，阻尼比 `γ=1`（即 `u_tt+2u_t+ω_n²u=0`）。

对周期为 `T` 的循环谱，位于 `t_j` 的单元冲击对之后某时刻 `τ` 的接触弦速贡献为
`R(τ)=Σ C_n B_n e^{−γτ}(cos ω_d τ − γ/ω_d · sin ω_d τ)`。
把 `t_j` 的冲击向过去各周期求和，得到闭式几何级数（`green_matrix`），从而直接构造
**周期稳态的格林矩阵** `G[i][j]`（第 j 锤每周期冲击对第 i 锤落下前接触弦速的贡献总和）。

稳态是线性互补问题（LCP）：

```
cv_i = Σ_j G[i][j]·d_j ,   d_j = max(0, V_j − cv_j)
```

由于每锤只有"击/漏"两态且实际至多 8 锤，`solve_lcp` 用**活动集枚举**（≤255 个子集）精确求稳态，不依赖初值、不受时间步长影响；并再用独立的时间推进法（`analyze_by_marching`）交叉验证（见测试）。

> 说明：题目给的两位/四位小数参考值（0.9048、−0.8014、1.3573、−1.0877）由本模型在细档分辨率下精确复现到 1e-5 以内；本实现给出的完整精度为 `0.9048422, −0.8013719` 与 `1.3572625, −1.0876713`。

---

## 2. HTTP API

服务默认监听 `8080`（`PORT` 环境变量可改）。

| 方法 | 路径 | 作用 |
|---|---|---|
| GET | `/healthz` | 存活探针，返回 `{"ok":true}` |
| GET | `/score` | 读回当前谱 + 当前谱的稳态分析 |
| GET | `/analysis` | `/score` 的兼容别名（同样返回谱与分析） |
| POST / PUT | `/score` | 提交整份循环谱 |
| POST / PATCH | `/score/strikes/{index}/speed` | 只改第 `index` 锤的速度 |

### 提交谱

```bash
curl -s -X POST localhost:8080/score -H 'Content-Type: application/json' -d '{
  "period_ms": 202,
  "strikes": [
    {"time_ms": 0,   "speed_mps": 1.0},
    {"time_ms": 102, "speed_mps": 1.0}
  ]
}'
```

约束：`period_ms ∈ [100,500]`；`strikes` 数量 1–8；`time_ms` 为 `[0,period_ms)` 内的**整数毫秒**且互不相同；`speed_mps ∈ [0.1,2.0]`。也接受紧凑写法 `[time_ms, speed_mps]` 与 `period`/`speed` 别名，提交时按时间自动排序。非法输入返回 `400` 与 `{"error": "..."}`。

### 只改一锤

```bash
curl -s -X PATCH localhost:8080/score/strikes/1/speed \
     -H 'Content-Type: application/json' -d '{"speed_mps": 1.5}'
```

### 响应（改动类请求）

```json
{
  "sequence": 2,              // 全局严格递增，用于并发定序
  "adopted": false,           // 有漏音 -> 保留原谱
  "reason": "miss_detected",
  "revision": 1,              // 仅换谱成功时 +1
  "resolution_modes": 2048,   // 细档分辨率
  "candidate": { "...": "提交的谱" },
  "analysis": {
    "missed_count": 1,
    "strikes": [
      {"index":0,"time_ms":0,  "speed_mps":1.0,"contact_velocity_mps":1.3572625,"missed":true},
      {"index":1,"time_ms":102,"speed_mps":1.5,"contact_velocity_mps":-1.0876713,"missed":false}
    ]
  },
  "score": { "...": "当前生效的谱（被拒时为原谱）" },
  "current_analysis": { "...": "当前生效谱的分析" }
}
```

**换谱策略**：候选谱只要 `missed_count > 0` 就**不采纳**，`score` 原样返回旧谱；全部无漏音才替换并令 `revision += 1`。

### 并发一致性

每个改动请求在同一把互斥锁下依次完成"校验 → 求稳态 → 采纳/保留"，并在持锁期间分配 `sequence`。因此所有并发答复按 `sequence` 排序即构成一个串行顺序，且：
- `sequence` 连续且唯一；
- 排序后逐条重放，每条答复里的 `score` 与上一条链式一致；
- 最终 `GET /score` 与重放终点完全相同。

`tests/concurrency_check.py` 会实际校验这三点。

---

## 3. 台架（两档分辨率对照）

`hammer-bench` 直接链接 C++ 求解库，对同一批谱分别用**粗档 256 模态**、**细档 2048 模态**、**参考档 8192 模态**求解，以参考档为准报告各档最大绝对误差（m/s）。

```bash
make bench
./build/hammer-bench --cases 41                 # 人类可读
./build/hammer-bench --cases 41 --json --out evidence/bench.json
```

本机结果（见 `evidence/bench.json`）：

| 指标 | 值 |
|---|---|
| 细档最大绝对误差 | ≤ 1e-9 m/s（远低于 0.001 要求） |
| 粗档最大绝对误差 | ~2e-6 m/s |
| 漏音标记粗/细档一致性 | 41/41 一致 |
| 峰值常驻内存 | < 4 MiB（要求 ≤ 16 MiB） |
| 最坏单次分析（8 锤、500 ms 周期） | ~10 ms |

台架以 `fine_abs_err ≤ 1e-3` 且 `peak_rss ≤ 16 MiB` 作为退出码门禁。

---

## 4. 构建与运行

```bash
make            # 构建服务与台架
make test       # C++ 单元/交叉验证测试
make bench      # 分辨率对照

python3 -I tests/acceptance.py   # 端到端验收（自动拉起服务）
```

### Docker Compose

```bash
docker compose up --build
# 服务：http://localhost:8080
```

容器以非 root 运行、只读根文件系统、丢弃全部 capability，并用内置 `--healthcheck` 子命令做健康探针（无需镜像内安装 curl）。

---

## 5. 目录

```
include/hammer/physics.hpp   求解库接口
src/physics.cpp              模态格林函数 + LCP 稳态 + 时间推进行解法
src/service.cpp              HTTP 服务（并发定序、换谱策略）
src/json.hpp                 无依赖 JSON
bench/bench.cpp              两档分辨率 + 内存台架
tests/test_solver.cpp        求解器单元/交叉验证
tests/concurrency_check.py   并发串行一致性检查
tests/acceptance.py          端到端验收
tests/reference_values.py    纯 Python 独立参考值复算（不与 C++ 共享代码）
scripts/verify.sh            一键复现全部验收
evidence/                    验收产生的证据（verification.txt、bench.json）
```

## 6. 一键复现

```bash
bash scripts/verify.sh            # 默认写入 evidence/
bash scripts/verify.sh --out DIR  # 或 $SOLO_CHECK_OUTPUT_DIR
```

脚本依次执行：构建 → C++ 单元/交叉验证 → 纯 Python 独立参考值复算 → 两档分辨率与内存台架（含门禁） → 拉起服务跑端到端验收（含 24 线程并发定序检查）→ 记录服务常驻内存。

## 7. 假设与约定

- 接触弦速在**落下前瞬间**取值（含本周期此前各锤及全部历史周期的累计响应）。
- `time_ms=0` 的锤属于当前周期起点，其读数包含上一周期尾部响应；与 `time_ms=period` 在闭式求和中等价。
- 漏音判据为严格 `V > cv` 才击弦（题面"锤速更大时"），`V == cv` 视为漏音。
- 离散分辨率下的冲击增量做了精确归一，保证"使加权均值达到锤速"在截断模型内严格成立。
