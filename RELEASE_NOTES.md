# v2.17.10 发布说明

2.17.10 在名称读取结果中增加标识符定界标志。

## 变更

- `quoted_identifier` 为 1 表示该名称已确认带定界符；裸名或未定位来源的名称为 0。例如，`CLOSE "MiX"` 与 `CLOSE MiX` 的 `value` 均为 `MiX`，标志分别为 1 和 0。
- 单项、批量及 selector 读取结果一致；显式名称改写后，标志反映替换后的拼写。

## 接口兼容性

- `sqlparser_name_view_t` 新增 `unsigned char quoted_identifier`。公共函数签名和 selector 保持不变，调用方需使用新头文件重新编译。

## 调用规则

- 成功解析后可在同一 handle 上连续执行 apply/deparse。deparse 成功不销毁 handle；返回的 SQL 字符串独立分配，由调用方通过 `sqlparser_string_free()` 释放。
- apply 或 deparse 失败后释放内部状态，handle 只能销毁一次，不得继续读取、重试或改写。需要恢复时，使用调用方保存的 SQL 创建新 handle。
- 每次非空 apply 都使旧借用视图失效，包括同值替换及先修改后撤销；成功后必须重新获取视图。只有成功的空 patch 列表保留视图。
- 调用方 SQL 不被修改，source selector 按顺序读取当前状态。已返回的独立 SQL/JSON 字符串不受后续 handle 修改或销毁影响。
- 便捷修改接口沿用相同的失败处理要求；一个 handle 不支持并发修改。

检查入口见[测试说明](tests/README.md)，计时口径与复现命令见[基准测试说明](bench/README.md)。
