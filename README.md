# Mantella Greeting Variants

让 Skyrim NPC 路过问候更有情境感、更多样化。本仓库整合了实现该功能所需的全部子项目。

---

## 子项目结构

```
Mantella-greeting-variants/
├── Mantella/                  # Python 服务端（git submodule）
├── Mantella-Spell/            # Papyrus 脚本 + ESP（git submodule）
├── mantella-greeting/         # 新建 SKSE 插件：拦截 ambient greeting
└── mantella-vanilla-dialogue/ # 参考 SKSE 插件：拦截主动对话
```

---

## 功能概述

### 阶段 A — 主动对话问候变体（已完成）

在 `Mantella/src/config/definitions/prompt_definitions.py` 的 Skyrim prompt 模板中追加指令，让 LLM 根据当前时间、地点、天气自然变化开场白。

**改动文件：** `Mantella/src/config/definitions/prompt_definitions.py`（两处，各 ~1 行）

### 阶段 B — 拦截原版路过问候（已完成）

NPC 路过玩家触发 ambient greeting 时，SKSE 插件拦截 `Actor::SayTo`，异步调用 `POST /mantella_greeting`，将 LLM 生成的台词通过 Papyrus 链路播出。

| 组件 | 位置 | 状态 |
|------|------|------|
| `POST /mantella_greeting` 端点 | `Mantella/src/http/routes/greeting_route.py` | 完成 |
| 角色富化 helper | `Mantella/src/character_loader.py` | 完成 |
| SKSE hook（`Actor::SayTo`） | `mantella-greeting/plugin.cpp` | 完成 |
| Papyrus wrapper | `Mantella-Spell/Scripts/Source/MantellaConversation.psc` | 完成 |

---

## 快速开始

### 1. 克隆（含 submodule）

```bash
git clone --recurse-submodules <this-repo-url>
```

### 2. Python 服务端

```bash
cd Mantella
pip install -r requirements.txt
python main.py
```

### 3. SKSE 插件编译

```bash
cd mantella-greeting
cmake --preset release
# 将生成的 MantellaGreeting.dll 复制到 Data/SKSE/Plugins/
```

### 4. Papyrus 脚本

重新编译 `Mantella-Spell/Scripts/Source/MantellaConversation.psc`（已新增 `SpeakGreetingLine`）。

---

## INI 配置（MantellaGreeting.ini）

| 键 | 默认值 | 说明 |
|----|--------|------|
| `HttpPort` | `5000` | Mantella Python 服务端口（MCM 优先） |
| `GreetingTimeoutMs` | `10000` | HTTP 读取超时（毫秒） |
| `GreetingWaitSecs` | `3.0` | 原版问候结束后等待时长（秒） |

---

## 线程模型

```
游戏线程:  Actor::SayTo hook 触发
           → 调用原版（始终执行）
           → 收集 GreetingRequestDTO（所有 RE 字段在游戏线程读取）
           → detach 后台线程
后台线程:  WinHTTP POST /mantella_greeting
           ├─ 成功 → AddTask → SpeakGreetingLine（Papyrus）
           └─ 失败/超时 → 静默丢弃（原版已播）
```

---

## 注意事项

- **vtable 常量待验证**：`RELOCATION_ID(261916, 268205)` 和 vtable index `0xA8` 为估算值，编译后需对照 Address Library 确认（log 中会输出 vtable 地址）。
- **Mantella-Spell** 中的 `SpeakGreetingLine` 需重新编译 Papyrus 脚本后生效。
- 本插件不影响现有主动对话流程。
