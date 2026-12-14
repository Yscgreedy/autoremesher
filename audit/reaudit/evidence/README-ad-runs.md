# AD 审计（05）的运行证据

> 状态：2026-11 快照 / 对应 commit `0374d9b`（二进制 1.3.1+1.3.0-1-g0374d9b） / 历史记录

本文件只登记 `05-ad.md` 用到的运行。同一目录下的 `runtime-*` 属于运行面审计（03），不在这里。
每次运行都是：`<bin> -i .agents/research/_probe/body_a0.obj -o <out>.obj --target-quads 600 [flags] --report <out>.report.json`
其中 `<bin>` = `build/cli/dist/autoremesher.exe`（1.3.1+1.3.0-1-g0374d9b，2026-11-30 08:31 构建）。

| id | 变量 / 旗标 | sha256(out.obj) | 关键读数 |
|---|---|---|---|
| E0 | 无（base） | `29c2d60d…` | quads 586 / predicted 623 / actual 586 / nonQuads 0 / holes 14 封 42 面 |
| E0' | 再跑一次 | `29c2d60d…` | 与 E0 逐字节相同 → 本机可复现 |
| E2 | `AR_LEGACY_EXTRACT=1` | `4b2571d8…` | quads 585、nonQuads 74、交付面 659 |
| E3 | `AR_LEGACY_UV=1` | `8b25f4b5…` | uv islands 47→130、seams 432→544 |
| E4 | `AR_LEGACY_SNAP=1` | `9d35a092…` | quads 606 |
| E5 | `AR_LEGACY_MASKED_SOLVE=1` | `f53f402a…` | 424 叶中 24 变，全部 1e-8 量级 |
| E6 | `--assume-yield 0.80` | `4df88188…` | actual 731（+24.7%）、predicted 618（−0.8%） |
| E7 | `--sharp-edge 30` | `4c441073…` | quads 495（−15.5%）、facesAdded 56 |
| E8 | `--symmetry x` | `1e2e9cef…` | quads 606、nonQuads 45、mirrored 325、clipped 54 |
| E9 | `--no-uv-pack` | `d2e22208…` | UV 坐标变、岛数不变（47） |
| E10 | `--no-uv` | `1ca6d61c…` | uvStats 整块消失 |
| E11 | `--auto-select` | `d2d686b9…` | 交付 595 面、holes 25、islands 34 |
| E12 | `--absolute-tolerance` | `29c2d60d…` | 与 E0 相同 → thread_local 量化步长在此输入不显影（null result） |
| E13 | `--legacy-holes` | `29c2d60d…` | 与 E0 相同 → 孔洞策略在此输入不显影（null result） |
| E14 | `--check-only` | 无产物 | 不写 .obj，协议仍给输入统计 |

报告差异的统计口径：把 `report.json` 展平成叶子路径（base 424 个叶子），逐键比较。
`E2–E5` 分别有 207 / 81 / 174 / 24 个叶子变化，**0 个叶子提到触发它的变量名**。
