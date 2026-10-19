# v2.17.8 发布说明

2.17.8 修复带前缀字符串的识别与改写，并完善字面量来源关联。

## 变更

- 补齐 Oracle `U/u` 和 MySQL 文本字符集引入符的字符串识别与内容替换，保留前缀语义。
- 修正 `UESCAPE` 与 `N` 混用及 Oracle 多表 INSERT 中的字面量来源关联，补充相关 JSON 回归用例。

## 接口兼容性

- 公共函数签名、结构体布局、selector 及调用规则与 2.17.7 保持一致。

## 调用规则

- 成功解析后可在同一 handle 上连续执行 apply/deparse。deparse 成功不销毁 handle；返回的 SQL 字符串独立分配，由调用方通过 `sqlparser_string_free()` 释放。
- apply 或 deparse 失败后释放内部状态，handle 只能销毁一次，不得继续读取、重试或改写。需要恢复时，使用调用方保存的 SQL 创建新 handle。
- 每次非空 apply 都使旧借用视图失效，包括同值替换及先修改后撤销；成功后必须重新获取视图。只有成功的空 patch 列表保留视图。
- 调用方 SQL 不被修改，source selector 按顺序读取当前状态。已返回的独立 SQL/JSON 字符串不受后续 handle 修改或销毁影响。
- 便捷修改接口沿用相同的失败处理要求；一个 handle 不支持并发修改。

检查入口见[测试说明](tests/README.md)，计时口径与复现命令见[基准测试说明](bench/README.md)。
