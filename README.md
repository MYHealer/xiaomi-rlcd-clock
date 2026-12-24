# 小米墨水屏时钟 / Xiaomi RLCD Clock

基于 **ESP32-S3 + 4.2 寸反射式 LCD（RLCD）** 的低功耗桌面时钟，深度集成小米生态：
小米云笔记/待办双向同步、小米账号扫码登录、MiPlay 无线投屏、airkan 妙享遥控。

> 私有仓库：创作开发记录。公开仓 `MYHealer/ESP32-S3-RLCD-4.2` 仅在需要时单独发布。

---

## 功能总览

| 模块 | 能力 |
|------|------|
| **小米云笔记 / 待办** | 双向同步（拉取 + 写回），清单子项勾选、eTag 一次性令牌管理 |
| **小米账号登录** | 扫码登录（`longPolling` 二维码） + AP 门户登录（备用） |
| **MiPlay 投屏** | RTSP 接收 + 播放控制 + 歌词 + 封面取色 |
| **airkan 遥控** | 手机妙享遥控（HTTP 认证 + TCP 按键），方向键移焦点 / OK 选择 |
| **DLNA** | MediaRenderer 接收（与 MiPlay 双协议共存） |
| **基础功能** | 天气、农历、每日一言、番茄钟、闹钟、相册轮播 |
| **小智 AI** | 语音对话（ESP-SR + 云端 MCP） |

## 硬件

- **主控**：ESP32-S3（16MB Flash，8MB PSRAM）
- **屏幕**：4.2" 反射式 LCD（RLCD，400×300），SPI
- **音频**：I2S 输出（PCM5102A 类）+ 喇叭
- **输入**：BOOT / KEY 双按键，旋钮编码器（部分板型）
- **存储**：TF 卡（SDMMC 1-bit，笔记/待办持久化缓存）
- **调试口**：串口 = COM38（本项目实测）

---

## 构建与烧录

安装并激活 **ESP-IDF v5.5.x**（实测 v5.5.4），进入本目录：

```sh
idf.py build
idf.py -p COM38 app-flash        # ★ 只烧 app 分区，保留 WiFi 配置与账号凭据
```

**烧录纪律**：测新固件只烧 **app 分区**。烧 `flash`（全量）会覆盖 NVS，清空
设备已保存的 WiFi SSID/密码与小米账号凭据，需重新配网 + 扫码登录。

首次构建需联网，由组件管理器按 `dependencies.lock` 下载 LVGL、ESP-SR 等依赖到
`managed_components/`（该目录不入库）；语音模型由构建过程生成。

---

## 目录结构

```
main/
  core/        任务编排、事件组、工作页状态、OTA
  network/     小米笔记同步、QR 登录、WiFi、天气、NTP、TF 卡持久化
  ui/          LVGL 页面（时钟/笔记/待办/设置/MiPlay 播放器/QR 登录）
  input/       按键任务（BOOT/KEY）、旋钮
  audio/       音频服务、提示音
  miplay/      MiPlay 播放状态、歌词桥接
  remote/      airkan 妙享遥控
  storage/     配置持久化
components/    板级驱动（port_bsp/app_bsp/display/lvgl）、歌词拉取、MiPlay 遥控
tests/         宿主机单元测试（60+，不依赖硬件）
simulator/     SDL 桌面预览
tools/         调试脚本（串口抓取、UDP 命令通道、NVS 探针）
```

---

## 关键实现要点

反射屏 + 低功耗场景下踩过的坑，记录在此避免重犯：

### 反射屏刷新
- **LVGL 文字变更后必须显式 `lv_refr_now()`** —— RLCD 无背光自刷新，不推送则屏幕不更新。
- **切页残留真因在帧缓冲而非刷新范围**：flush 只按脏区写帧缓冲，而 Display 推整块 ——
  需配合 `RLCD_ColorClear` + `RLCD_Display` 整屏清推。

### LVGL 并发（本项目最主要崩溃来源）
- **跨任务绝不能裸调 LVGL**。`network_sync` 任务曾直接调 `show_todo_list()` →
  `lv_obj_del()` 无锁归还 TLSF 池，与 LVGL 任务的 `lv_mem_buf_get()` 并发写坏
  free-list → 野指针 → `StoreProhibited`。
  **约定：非 LVGL 任务只置状态标志 + `notify_ui_task()`，真正的 LVGL 操作在 UI 任务执行。**
- **`lv_async_call()` 不是线程安全的**：它在调用时就内部 `lv_timer_create` +
  `lv_mem_alloc`，从非 LVGL 任务调用只是把崩溃换个位置。跨任务推送工作必须复用
  **已存在的、运行在 `lv_timer_handler()` 内**的定时器。
- `lv_timer_del` 在定时器回调内删除自身是**安全的**（LVGL 内部有 `timer_deleted` 守卫）。

### 小米笔记 / 待办同步
- **`esp_http_client` 访问 `api.micloud.xiaomi.net` 必超时** → 改用 `esp_tls` 手写 HTTP。
- **`clientSign` 必须 URL 百分号编码**，否则签名校验失败。
- **eTag 是实体级一次性令牌**：update 成功即分叉 → 同一实体的多项变更**必须收拢成一次
  POST**，否则连勾多条只上去一条。
- **待办的 `status` 与 `isFinish` 正交**：混用会把「已完成」当「已删除」；
  清单的 `content` 是 JSON **字符串**，须二次 Parse。
- **中文字体缺 `☐☑✓` 字形** → 复选框须用 LVGL 绘制，不能用字符。
- **PSRAM 栈任务不能碰 NVS**（读也算）→ `cache_utils.c` 断言崩溃。
  凭据保存须移到内部 RAM 栈的 UI 任务。
- **新增同步位必须加入 `kNetworkSyncWakeBits`**，否则网络任务不被唤醒（60s 超时）。

### 列表 UI 状态
- **索引映射表不可兼两个语义**：`s_visible_indices[]` 曾同时承担「上一轮 下标→快照下标
  映射」与「本轮排序后新映射」，中间无屏障 → 「按 id 找回光标」语义错位，
  表现为**光标每几十秒自己漂一次**（周期同步触发重建时撞上）。
  **定稿：重建一律保留光标原下标，不按 id 找回** —— 光标是「屏幕格位」不是「数据锚点」。
- **patch 路径只改样式不重排** → 已完成项不会沉底；判据须含**顺序一致性**校验。

---

## 开发记录（近期）

### 2026-09-17 — 待办页光标自漂 + TLSF 池并发损坏
- **光标自漂**：根因见上「列表 UI 状态」。实测「空闲 15s 内 `sel=1 → sel=0`，
  全程零输入」定位；修复后「`sel=5` 空闲 95s、经历 2 次真实重建仍为 5」。
- **TLSF 池并发损坏**：`ui_todo_page.cpp` 是全项目唯一没有 `Lvgl_lock` 的路径，
  改为「置标志 + `notify_ui_task`」。修复后 `write_result` 稳定、云端确认 `isFinish:1`。
- **QR 登录页跨任务违例**：输入任务长按返回键原先直接调 `xiaomi_login_qr_hide()`
  （内部 `lv_timer_del` + `lv_obj_del` + `show_page` 全无锁）。
  改为 `xiaomi_login_qr_request_hide()` 只置原子标志，由该页已有的 500ms
  `poll_timer_cb`（运行在 `lv_timer_handler()` 内、天然持锁）消费。
  该页原本没有 UI 任务轮询通道（`ui_views.cpp` 不认识 `kXiaomiLoginQr`），
  复用它的既有定时器是唯一干净解法。

### 2026-09-16 — 待办同步链路
- 双向同步全量测试 **56/56 通过**（WiFi UDP 自动化、9 场景、eTag 竞态、ordinal 漂移）。
- 修复「连勾多条只上去一条」（四层根因，核心是 eTag 一次性 → 同清单必须收拢成一次 POST）。
- 修复「待办只显示 1~2 条 + 无法上下切换」（patch 分支上界是旧 `s_card_count`）。
- 修复「7/116」统计口径分叉 → 抽出 `calc_todo_stats()` 统一。

### 2026-09-16 — 小米账号 QR 扫码登录
全流程打通：`esp_tls` + `clientSign` URL 编码 + 凭据保存移出 PSRAM 栈。

### 2026-09-11~14 — MiPlay / airkan / DLNA
- MiPlay 投屏与反控（RTSP 三修复、封面四层根因、seek 对齐）。
- airkan 妙享遥控全链路（双端口、mDNS 三层伪装、RLCD 双协议共存）。
- TF 卡持久化笔记/待办缓存。

---

## 调试

### WiFi UDP 命令通道（推荐）
串口 **写**不稳定（ESP32-S3 原生 USB Serial/JTAG 一忙就 Write timeout），
故控制走 UDP **3333**，日志同时从 UDP 回传：

```sh
python tools/udp_cmd.py "s"              # 状态
python tools/udp_cmd.py "g"              # 待办页探针
python tools/udp_cmd.py "m 1" "o"        # 光标下移 / 确认
python tools/udp_cmd.py "p 10"           # 切到待办页
```

命令集：`t` 列表 · `c n k` 写清单 · `w n` 写待办 · `m 1|2` 移光标 · `o` 确认 ·
`p n` 切页 · `r` 触发同步 · `s` 状态 · `u` 统计文本 · `v` 版本记账 · `g` 页面探针

---

## 安全

**凭据绝不入库**。以下文件含明文小米账号凭据（`ssecurity` 是笔记 E2EE **主密钥**，
可解密全部笔记），已在 `.gitignore` 排除：

- `tools/nvsprobe/`、`tools/backup/` —— NVS 转储/备份（serviceToken + ssecurity + cuid）
- `_ref_*.txt`、`_phaseC.txt` —— 抓包还原的请求样本
- `coredump*.bin`、`crash_now.bin` —— 崩溃内存镜像
- `sdkconfig` —— 含 WiFi SSID/密码

> ⚠ **靠 grep 扫明文是不可靠的**：NVS 二进制备份里凭据按页打包，grep 命不中，
> 但烧回设备照样能读出。凭据类资产必须按**文件来源**排除。

---

## English

Standalone ESP-IDF **v5.5.x** project (tested on v5.5.4) for an ESP32-S3 based
reflective-LCD desk clock with deep Xiaomi ecosystem integration: two-way
Xiaomi Cloud notes/todo sync, QR-code account login, MiPlay screen casting, and
airkan remote control.

```sh
idf.py build
idf.py -p COM38 app-flash    # app partition only — preserves WiFi config & credentials
```

Key gotchas documented under 关键实现要点 above: reflective displays require an
explicit `lv_refr_now()`; never call LVGL from a non-LVGL task (corrupts the TLSF
pool free-list); `lv_async_call()` is not thread-safe at call time; Xiaomi's
`api.micloud.xiaomi.net` needs hand-written `esp_tls` HTTP rather than
`esp_http_client`; eTag is a single-use entity-level token so batch edits to the
same entity must coalesce into one POST.

**Credentials are never committed** — see 安全 above. Grep for plaintext is
unreliable for NVS binary dumps; exclude them by file provenance.
