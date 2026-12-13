# 约定 / Conventions

## 0. AI 参与 / AI contributions

AI 可以写代码，但责任不能外包。

这条不要求你读懂内核 —— 一个补丁为什么会踩坏块设备队列，那是评审要回答的问题。
它只要求你证明：**这段代码在你手上跑过。**

### 测试的四级 —— 每一级包含前面的等级

```
L1  功能        符合预期输入
                「它做的和它说的一样」

L2  普适        合法但未预期：换格式、换尺寸、换数量、换顺序、换加载组合
                「输入没被想到，但仍然是合法的，它依然正确」

L3  高压        违反**已声明**的前提：注释、文档、头文件里写着的 invariant
                「文档说『名字唯一』，那给它两个同名设备」

L4  超高压      违反**未声明**的前提：我们不知道自己有这个假设
                「先 A 后 B 和先 B 后 A 一样」这种话，从来没写下来过
```

**四级是累积的**：要到 L3，必须先过 L1 和 L2。跳过前面直接「打」，打出来的
是噪音，不是证据。

### 什么时候必须到哪一级

```
L1  每次改动

L2  改动涉及输入域：格式、布局、数量、组合、加载顺序

L3  以下任一条成立：
    · 涉及一条已经写下过的不变式
        例：块设备身份、名字唯一、阶段边界、交接区只能放 POD
    · 要测错误路径的语义（吞掉 / 崩溃 / 报错生效）
    · 怀疑写的是占位 / 示例代码（甚至严重怀疑）

L4  以下任一条成立：
    · 涉及内存布局、磁盘布局、驱动模型、启动链，
      且怀疑在违反了某个未声明的前提下很可能演化出问题
      —— 这一类最容易演化成系统乃至数据安全问题
    · 说不清它依赖什么前提
```

### L4 的定义里必须包含「可解释」

```
L4 = 违反未声明的前提  **且**  失败仍然可解释

可解释 = 返回值、日志、屏幕，三者对得上
```

**没有这一条，L4 就退化成「随机破坏一遍，没崩就算过」。** 那不是测试。

### 用这个项目自己的历史校准

```
L1  正常开机、dir、type                          一直过
L2  两盘两卷、换加载组合、二十轮                   抓到 D1P0 报 63488（几何串盘）
L3  违反已声明前提
    · 「我就是这块盘」被破                          blk_ctx 陈旧，读到另一块盘
    · 「名字唯一」被破                              第二个同名分区被静默拒掉
L4  违反未声明前提
    · 硬件「说成功但只搬了半个扇区」                跨页 PRP1，无报错，数据少一半
    · 「先 A 后 B」＝「先 B 后 A」                  切回 C: 时 gVols[0] 被覆盖
```

### 为什么只对 AI 产出的代码强制

人写代码时，脑子里有过「这个前提是什么」。AI 写代码时，这份前提是**隐式的、
没人检查过的** —— 测试就是那份检查。

人工写的代码不做强制要求：作者知道自己的前提，那是评审的事。

**做不到这一步的代码，不必提交 —— 不管它是谁写的。**

---

### English

AI may write code. Responsibility cannot be outsourced.

This rule does not ask you to understand the kernel -- why a patch corrupts the
block device queue is a question for the reviewer, not a gate you must clear
before submitting. It asks one thing: **that you prove the code ran in your hands.**

### Four levels of testing -- each level contains the ones before it

```
L1  functional   expected input is handled
                 "it does what it says"

L2  general      legal but unexpected: other formats, sizes, counts, orders,
                 other driver combinations
                 "the input was not anticipated but is legal, and it still works"

L3  high         a **declared** assumption is violated: an invariant written in
    pressure     comments, docs or headers
                 "the docs say names are unique; now hand it two devices with the
                  same name"

L4  extreme      an **undeclared** assumption is violated: a premise nobody
    pressure     wrote down, because nobody knew it was a premise
                 "A then B behaves like B then A" -- that was never written anywhere
```

**The levels are cumulative.** Reaching L3 means L1 and L2 already pass. Skipping
straight to "banging on it" produces noise, not evidence.

### Which level a change must reach

```
L1  every change

L2  changes touching the input domain: formats, layouts, counts, combinations,
    load order

L3  any one of:
    . touches an invariant that was already written down
        e.g. block device identity, unique names, the stage boundary,
        POD-only handoff data
    . you need to test error-path semantics (swallowed / crash / reported)
    . suspicion that the code is placeholder or example code (including strong
      suspicion)

L4  any one of:
    . touches memory layout, disk layout, the driver model or the boot chain,
      and is suspected of plausibly evolving into a problem once an undeclared
      premise is violated
      -- this is the kind most likely to become a system or data-safety problem
    . the person (or AI) writing the code cannot say what premises it relies on
```

of AI-produced code is not "written wrong" -- it is "looks entirely real but is a
### L4 must include "explainable"

```
L4 = an undeclared premise is violated  **and**  the failure stays explainable

explainable = the return value, the log and the screen agree with each other
```

**Without that clause, L4 collapses into "break things at random, and if nothing
crashes, call it a pass".** That is not testing.

### Calibrated against this project's own history

```
L1  normal boot, dir, type                        always passed
L2  two disks, two volumes, other driver
    combinations, twenty rounds                   caught D1P0 reporting 63488
                                                  (geometry from the wrong disk)
L3  a declared premise broken
    . "I am this particular disk" broken          stale blk_ctx, read another disk
    . "names are unique" broken                   second same-named partition was
                                                  silently rejected
L4  an undeclared premise broken
    . hardware "succeeded" but moved half a
      sector                                      page-crossing PRP1, no error,
                                                  data silently short
    . "A then B" == "B then A"                    switching back to C: overwrote
                                                  gVols[0]
```

### Why only AI-produced code is held to this

When a human writes code, the question "what are the premises" was in their head.
When AI writes code, those premises are **implicit and unchecked** -- testing is
that check.

Human-written code is not held to it: the author knows their premises, and that is
what review is for.

**If you cannot get that far, do not submit -- whoever wrote it.**

---

## 1. 提交信息：AI 产出的必须双语 / Bilingual required for AI-produced commits

**一句话**：谁写的决定要不要双语。

```
你自己写的（没有借助 AI）   中文或英文，一种就行
借助 AI 产出的             主题行必须是「中文 + English」
```

为什么这样分：强制所有人双语确实是在难为不写中文的人。但**AI 产出的东西**
是机器翻的，多给一行英文不增加任何人的负担 —— 而它能让公开仓库里看不懂
中文的人知道这次提交干了什么。

**主题行格式（需要双语时）**：

```
提交初始代码 Submit the initial code
```

正文可以只写中文。完整例子：

```
TNX 加载器 + 裸程序名执行；工具链拆到独立仓库

TNX loader + run programs by bare name; split toolchain out

- 新增 TNX 可执行格式 v1 与加载器
- 敲程序名（扩展名可选）直接执行，TNX <file> 改为查看信息

- add TNX executable format v1 and its loader
- running a program is now just typing its name; TNX <file> inspects
```

**AI 参与的提交还要带署名尾行**（和 README 里那条一致）：

```
Co-authored-by: DeepSeek <noreply@deepseek.com>
```

---

### English

**Who wrote it decides whether it is bilingual.**

```
written by you, without AI      one language is fine
produced with AI                the subject line must be "Chinese + English"
```

Why split it this way: forcing everyone to write bilingual subjects really is
unfair to people who do not write Chinese. But when AI produced the change, the
English line costs nobody anything -- and it is what lets a public repository
tell a non-Chinese reader what happened.

**Subject format (when bilingual is required):**

```
提交初始代码 Submit the initial code
```

The body may be Chinese only. Full example:

```
TNX 加载器 + 裸程序名执行；工具链拆到独立仓库

TNX loader + run programs by bare name; split toolchain out

- 新增 TNX 可执行格式 v1 与加载器
- 敲程序名（扩展名可选）直接执行，TNX <file> 改为查看信息

- add TNX executable format v1 and its loader
- running a program is now just typing its name; TNX <file> inspects
```

**Commits with AI involvement also carry the trailer:**

```
Co-authored-by: DeepSeek <noreply@deepseek.com>
```

---

## 2. 失败要响，不许静默 / Fail loud, never silently

这条是两次最贵的教训换来的：

- `t_read_file` 缓冲区满了却不报，内核映像被截断 1.5 KB，
  `LoadImage` 只回了一个没头没脑的 `Unsupported`
- `pmm_reserve` 因为 `gReady` 还没置位而**静默地什么都没做** ——
  位图上看不出来，日志里也没有任何迹象

**任何"可能悄悄没生效"的地方都要有断言或日志。**

### English

This rule comes from the two most expensive mistakes:

- `t_read_file` stopped silently when its buffer filled up; the kernel image was
  truncated by 1.5 KB and `LoadImage` answered with a bare `Unsupported`
- `pmm_reserve` did **nothing at all, silently**, because `gReady` was not set
  yet -- nothing showed in the bitmap and nothing showed in the log

**Anywhere a change can fail to take effect silently, there must be an assertion
or a log line.**

---

## 3. 编译器看不见的东西必须埋运行期自检

结构体偏移、ABI、格式布局，编译器一声不吭。所以：

- `LoadedImage.SystemTable == SystemTable` —— 校验 `EFI_LOADED_IMAGE_PROTOCOL` 的偏移
- `FirmwareVendor == "EDK II"` —— 校验 `EFI_SYSTEM_TABLE` 的偏移
- TNX 加载器的 `validate()` —— 每条规则失败都有**具体**理由，绝不部分加载

### English

Struct offsets, ABIs and format layouts are invisible to the compiler. So:

- `LoadedImage.SystemTable == SystemTable` -- validates the
  `EFI_LOADED_IMAGE_PROTOCOL` offset
- `FirmwareVendor == "EDK II"` -- validates the `EFI_SYSTEM_TABLE` offset
- the TNX loader's `validate()` -- every failed rule has a **specific** reason,
  and a partial load is never allowed

---

## 4. 每个改动都要能真的跑一遍

不是"看起来对"，是**在 QEMU 里启动过**。
`tools/build-run.ps1` 一键完成：编译 -> 组 ESP -> 造 FAT16 映像 -> QEMU/OVMF 启动 -> 打印串口日志。

`tnxdump -Validate` 可以在不启动 QEMU 的情况下校验一个 TNX —— 构建流水线里优先用它。

### English

Not "it looks right" -- **it was booted in QEMU**.

`tools/build-run.ps1` does the whole chain in one go: compile -> assemble the ESP
-> build the FAT16 image -> boot QEMU/OVMF -> print the serial log.

`tnxdump -Validate` checks a TNX without booting QEMU; prefer it inside a build
pipeline.

