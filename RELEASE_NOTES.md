# v2.17.9 发布说明

2.17.9 增加字面量字符串类型的读取与显式改写支持。

## 变更

- 字面量读写结构增加一字节 `string_type`，区分普通字符串、国家字符、转义形式、字符集引入符及十六进制、位串形式。
- 默认值沿用既有改写规则，显式类型按目标方言生成 SQL；内容保持文本表示，不进行字符集转换或二进制编解码。
- 补充 13 个方言入口的类型读取与改写回归用例。

## 接口兼容性

- `sqlparser_literal_view_t` 和 `sqlparser_literal_value_t` 新增 `uint8_t string_type`。调用方需重新编译；字面量输入结构须零初始化，`SQLPARSER_STRING_TYPE_AUTO` 为默认值 `0`。
- 未新增公共函数，selector 及调用规则保持不变。

## 调用规则

- 成功解析后可在同一 handle 上连续执行 apply/deparse。deparse 成功不销毁 handle；返回的 SQL 字符串独立分配，由调用方通过 `sqlparser_string_free()` 释放。
- apply 或 deparse 失败后释放内部状态，handle 只能销毁一次，不得继续读取、重试或改写。需要恢复时，使用调用方保存的 SQL 创建新 handle。
- 每次非空 apply 都使旧借用视图失效，包括同值替换及先修改后撤销；成功后必须重新获取视图。只有成功的空 patch 列表保留视图。
- 调用方 SQL 不被修改，source selector 按顺序读取当前状态。已返回的独立 SQL/JSON 字符串不受后续 handle 修改或销毁影响。
- 便捷修改接口沿用相同的失败处理要求；一个 handle 不支持并发修改。

检查入口见[测试说明](tests/README.md)，计时口径与复现命令见[基准测试说明](bench/README.md)。
