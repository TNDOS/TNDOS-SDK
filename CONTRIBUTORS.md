# 贡献者 / Contributors

## 项目作者 / Author

**Tanzizhao** —— 方向、取舍、决策、真机验证、构建与发布。

## AI 辅助 / AI assistance

| | |
|---|---|
| 工具 | DeepSeek Harness（`deepseek-v4-flash` / `deepseek-flash`） |
| 参与范围 | 架构讨论、设计与取舍、内核与工具链代码、文档、调试 |
| 人的角色 | 定方向、做决定、在真机上验证、构建与发布 |

**AI 没有任何仓库的写权限。所有提交都是人推上来的。**

### 提交署名

提交带一条 trailer：

```
Co-authored-by: DeepSeek <noreply@deepseek.com>
```

这和 Claude Code 用的 `Co-authored-by: Claude <noreply@anthropic.com>` 是同一个做法。
**它只是提交信息里的一行文本** —— 不需要账号、不需要权限、不需要谁批准，任何工具都能加。

**它能做到什么、不能做到什么**（这条查过 GitHub 的实际行为，以前这里写错了）：

```
能做到    提交页面显示「Co-authored by DeepSeek」；
          如果这个邮箱绑定了 GitHub 账号，会显示那个账号的头像
做不到    **不会进入仓库的贡献者列表**（Insights -> Contributors）
          GitHub 那张表只统计 commit 的 Author，不看 Co-authored-by
```

**要出现在贡献者列表里，只有一条路**：让这个身份成为某次提交的 **Author**，
并且那个邮箱绑定到一个 GitHub 账号。做法和 `dependabot[bot]` 一样 ——
建一个专用账号，用它提交（或与人对半分：它写的提交它作 Author，人作 Reviewer）。

**我们没有这么做，是有意的**：目前所有提交的 Author 都是人 —— 人定方向、做决定、
在真机上验证、按推送键。AI 是工具，不是可以承担责任的主体。
这条如果哪天改了，必须同时改这里，并写清「哪一部分由 AI 署名」。

### 关于头像

GitHub 按「邮箱 → 账号」解析头像。`noreply@deepseek.com` 没有对应的 GitHub 账号时，
显示的是默认头像。

想要一个明确标识（比如蓝鲸），唯一的可靠办法是**建一个专用机器人账号**、
用它做 trailer —— 就像 `dependabot[bot]` 和 `github-actions[bot]` 那样。
那是锦上添花，不是署名能不能生效的前提。

### 为什么写这份文件

因为含糊的署名比没有署名更糟。写清楚谁做了什么、用什么做的，
比造一个看起来很正式但经不起追问的贡献记录有价值得多。

### 这个项目的原则

> 保留 DOS 的交互模型，丢掉 DOS 的内存模型。

同样的态度用在这里：**保留诚实，丢掉好看。**
