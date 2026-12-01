# SQL 用例矩阵

本文件记录 `tests/cases/sql_batch_input.json` 覆盖的回归用例。对每条 final 用例，runner 验证未修改 SQL 的反解析结果与输入逐字节一致、实际 View 与期望 JSON 结构相等，并独立执行每个 patch 检查项；含 `batch` 的检查项一次提交其全部成员。patch 后 SQL 必须与 `patch.deparse` 逐字节一致，重新解析后再次反解析仍须一致，且 patch handle 与重新解析 handle 的 View 输出必须一致。用例提供 `bind_occurrences` 时，runner 还会对原 SQL 及每个 patch 后 SQL 的 `position`、`kind`、`key` 和原始 `sql` 逐项精确校验，重复 key 不合并，`position` 按整段 SQL 连续编号。

## 通用名称的定界符

13 个方言夹具包含 85 条 `*-name-quote-*` 正例和 38 项独立名称 patch 检查，覆盖索引名、保存点名及同句内相同拼写的字段；预备语句、游标和通知频道按相应方言语法覆盖。SQL Server 的游标与 PostgreSQL 的预备语句不混用；MySQL 及达梦预处理后仅暴露内部名称的语句不在本组范围内。

`name_views` 按语句排列，每项断言指定名称索引、`owner_type`、`field_name`、解码后的 `value` 和布尔值 `quoted_identifier`。只为 SQL 中实际出现的名称指定索引；空列表要求该语句没有名称，例如 `CLOSE ALL`，区别于 `CLOSE "ALL"`。单项、批量和 selector 读法须一致。名称 patch 还在改写 handle 和重新解析的 handle 上分别校验；原有 View 和反解析断言保持不变。

语法参考：[PostgreSQL 游标](https://www.postgresql.org/docs/17/sql-close.html)、[SQL Server 游标](https://learn.microsoft.com/en-us/sql/t-sql/language-elements/deallocate-transact-sql)、[MySQL 保存点](https://dev.mysql.com/doc/refman/8.4/en/savepoint.html)、[Oracle 保存点](https://docs.oracle.com/en/database/oracle/oracle-database/19/sqlrf/SAVEPOINT.html)、[达梦保存点](https://eco.dameng.com/document/dm/zh-cn/pm/consistency-concurrency.html)、[Vastbase G100 PG 通知](https://docs.vastdata.com.cn/zh_CN/VastbaseG100/V3.0.8/1/34c7fe1573c54efb93fce7d8e159ef21)、[KingbaseES SQL 参考](https://help.kingbase.com.cn/v8/development/sql-plsql/sql/index.html)及[SQL Server 模式游标](https://help.kingbase.com.cn/v9.4.12/development/application-develop-guide/reference/sqlserver/language_elements/cursor/overview.html)。

## 字面量字符串类型读写合同

13 个现有 JSON 夹具包含 73 条 `*-literal-type-*` 正例和 284 个独立 typed literal patch 检查，并为 336 条既有用例补充类型读取断言。

- `sqlparser_literal_view_t` 和 `sqlparser_literal_value_t` 的 `string_type` 占一个字节。类型代码必须可区分；`AUTO = 0` 供输入使用，不作为具体读取类型。不对整个结构体的大小作一字节增量假设。
- JSON 的 `literal.string_type` 使用符号名称，对应 `SQLPARSER_STRING_TYPE_` 加大写名称；数值编码不写入夹具。省略该项与显式 `auto` 沿用既有改写规则，显式 `plain` 输出普通字符串，其他类型按指定形式输出。Q/NQ、Unicode 转义和 dollar quoting 的默认规范化保持原有行为。
- `literal_types` 逐项检查 C 读取接口的类型和内容，不改变原有完整 View 比较。`reader` 指定 literal、insert_cell、assignment、where_literal 或 QueryGraph 的 value/cell/assignment/session/like_escape 入口；`statement` 和 `index` 从零开始，insert_cell 另带 `column`。patch 后对原 handle 和重新解析的 handle 分别读取。
- 字符串内容沿用文本参数；只执行生成合法 SQL 所需的转义，不进行字符集转换或二进制编解码。例如 hex 输入 `4142` 输出 `X'4142'`，bit 输入 `0101` 输出 `B'0101'`。显式类型覆盖原类型，未修改的相邻字面量及同内容、不同前缀的字面量分别检查。
- 驱动通过 typed literal 参数提交改写，逐项校验类型与内容；十六进制和位串按字面量读取，不作为绑定参数。

| 入口 | 新用例 | 新 patch 检查 | 新类型覆盖 |
| --- | ---: | ---: | --- |
| PostgreSQL | 7 | 30 | N、E、U&、dollar quoting、X、B |
| MySQL | 19 | 74 | N、X/0x、B/0b、字符集引入符及组合 |
| Oracle | 5 | 20 | N、U、Q、NQ |
| SQL Server | 3 | 10 | N、0x |
| 达梦 | 5 | 20 | N、Q、NQ、0x |
| Vastbase Oracle | 4 | 15 | N、Q、NQ |
| Vastbase MySQL | 2 | 5 | N |
| Vastbase PostgreSQL | 3 | 10 | N、dollar quoting |
| Vastbase SQLServer | 3 | 10 | N、0x |
| KingbaseES Oracle | 6 | 25 | N、Q、NQ、U&、dollar quoting |
| KingbaseES MySQL | 6 | 25 | N、X/0x、B/0b |
| KingbaseES PostgreSQL | 7 | 30 | N、E、U&、dollar quoting、X、B |
| KingbaseES SQLServer | 3 | 10 | N、0x |

MySQL 引入符覆盖 `_utf8`、`_utf8mb3`、`_utf8mb4`、`_latin1`、`_binary` 文本，以及 `_utf8mb4` / `_binary` 与 X、0x、B、0b 的组合；不将所有字符集与所有方言作笛卡尔积。前缀大小写、Q 分隔符、dollar tag 和 UESCAPE 字符不作为独立类型代码。既有用例补充 SELECT、INSERT、UPDATE、DELETE、MERGE、INSERT ALL/FIRST、表达式、CTE、子查询、DDL、session 及 LIKE ESCAPE 的适用入口。

语法依据：[MySQL 引入符](https://dev.mysql.com/doc/refman/8.4/en/charset-introducer.html)、[十六进制](https://dev.mysql.com/doc/refman/8.4/en/hexadecimal-literals.html)、[位串](https://dev.mysql.com/doc/refman/8.4/en/bit-value-literals.html)、[PostgreSQL 词法](https://www.postgresql.org/docs/17/sql-syntax-lexical.html)、[Oracle 字面量](https://docs.oracle.com/en/database/oracle/oracle-database/19/sqlrf/Literals.html)、[Oracle OCI 的 U 形式](https://docs.oracle.com/en/database/oracle/oracle-database/19/nlspg/programming-with-unicode.html)、[SQL Server 常量](https://learn.microsoft.com/en-us/sql/t-sql/data-types/constants-transact-sql)、[达梦常量](https://eco.dameng.com/document/dm/zh-cn/pm/dm_sql-introduction.html)、[KingbaseES V8 常量](https://help.kingbase.com.cn/v8/development/sql-plsql/sql/datatype.html)、[KingbaseES MySQL 常量](https://help.kingbase.com.cn/v9.3.11/development/application-develop-guide/reference/mysql/structure_language/literal_values.html)。Vastbase 仅沿用各兼容入口已有夹具确认的形式，不自动继承其他方言的全部语法。

## 字符串前缀与 Unicode 转义

`*-prefix-*` 包含 89 条正例、255 个独立单项 patch 检查，使用现有 JSON 驱动和 typed literal 参数，不新增公共字段或测试入口。

| 方言入口 | 用例 | patch 检查 | 范围 |
| --- | ---: | ---: | --- |
| Oracle | 24 | 72 | `U/u` 识别、内容替换、N/Q/NQ 混用、INSERT ALL/FIRST |
| MySQL | 23 | 69 | `_utf8mb4`、`_utf8`、`_latin1`、多行 VALUES、INSERT SET、ON DUPLICATE KEY UPDATE |
| PostgreSQL | 14 | 38 | `U&... UESCAPE` 与后续 N 字面量的来源关联 |
| KingbaseES PostgreSQL | 14 | 38 | 同上 |
| KingbaseES Oracle | 14 | 38 | 同上，MERGE 使用该入口的合法语法 |

覆盖 SELECT、INSERT、UPDATE、DELETE、适用方言的 MERGE，以及 WHERE/IN、函数参数、CASE、JOIN、CTE、子查询、UNION 等位置。Oracle/MySQL 还覆盖 HAVING、ORDER BY、默认值、CHECK 与视图定义。完整 View 明确检查字符串类型、内容及 selector；typed literal 替换保留原前缀语义，显式 SQL 片段按传入内容处理。同内容字面量、普通字符串和未修改值分别核对，不能按字符串内容合并来源记录。

Oracle U 用例使用已确认的 ASCII 载荷，不推定未公开的传输转义格式；替换后的 U 前缀采用大写，未修改片段保持原样。MySQL 增补中文、四字节字符、单引号和反斜杠内容。Unicode 转义组核对解码后的字符串；修改 N 值不得把前缀移到相邻 Unicode 或普通字符串，N 在前及省略 UESCAPE 的写法作为正常对照。

语法依据：[Oracle OCI NCHAR 字面量替换](https://docs.oracle.com/en/database/oracle/oracle-database/19/nlspg/programming-with-unicode.html)、[MySQL 字符集引入符](https://dev.mysql.com/doc/refman/8.0/en/charset-introducer.html)、[PostgreSQL Unicode 转义](https://www.postgresql.org/docs/current/sql-syntax-lexical.html)、[KingbaseES 常量](https://help.kingbase.com.cn/v8/development/sql-plsql/sql/datatype.html)。未取得直接语法依据的其他兼容入口不套用新增写法；`_binary` 的二进制语义不纳入普通文本字符串预期。

Unicode 转义字符串经过 AST 输出时沿用既有规范化，可输出为解码后的等值普通字符串；这不改变 N、U 或字符集引入符所携带语义必须保留的要求。

## 赋值复制的标识符定界信息

13 个现有方言夹具中的 `*-identifier-clone-*` 包含 117 条正例，每个入口 9 条，共 549 个独立检查项。其中 95 项为同批提交，合计执行 670 个 patch 操作。用例参数和预期结果均保存在 JSON 中，测试驱动只读取参数和执行断言；普通检查项仍从原 SQL 独立开始。

| 方言入口组 | 新增用例 | 检查项 | 赋值语句范围 |
| --- | ---: | ---: | --- |
| PostgreSQL、Vastbase PostgreSQL、KingbaseES PostgreSQL | 27 | 132 | UPDATE、MERGE UPDATE、ON CONFLICT UPDATE |
| MySQL、Vastbase MySQL、KingbaseES MySQL | 27 | 126 | UPDATE、ON DUPLICATE KEY UPDATE、多表 UPDATE 限定目标 |
| Oracle、达梦、Vastbase Oracle、KingbaseES Oracle | 36 | 168 | UPDATE、MERGE UPDATE、MERGE 限定目标 |
| SQL Server、Vastbase SQL Server、KingbaseES SQLServer | 27 | 123 | UPDATE、MERGE UPDATE、命名参数同批改写 |

验收范围：

- `insert_assignment` 使用 `name + source_selector`，保留新增目标名称的定界符和 `quoted_identifier`。覆盖小写、大写、混合大小写、保留字、空格和转义定界符；未定界名称保留未定界状态。
- 覆盖 SET 列表头、中、尾插入，保留源赋值、其他赋值、WHERE 条件以及已有的定界表名和列名。限定目标分别使用 MySQL 多表 UPDATE 和 Oracle/达梦兼容的 MERGE 语法。
- RHS 覆盖整数、字符串、表达式、字段和各入口支持的 bind。命名及位置 bind 断言保留每次 occurrence 的编号、key 和 SQL token。
- 同批覆盖先复制再替换右值，以及后续复制读取前序 patch 更新后的值。完整 SQL 片段插入作为独立对照，同样检查 SQL 和查询图，不因输出 SQL 正确而跳过 View 对账。
- 输出必须保留显式定界形式，且改写 handle 与重新解析 handle 的 View 一致；不能以重新添加引号后的输出掩盖内部 `quoted_identifier` 丢失。

语法依据为各方言的官方标识符及 DML 规则：[PostgreSQL 标识符](https://www.postgresql.org/docs/17/sql-syntax-lexical.html)、[MERGE](https://www.postgresql.org/docs/17/sql-merge.html)、[INSERT ON CONFLICT](https://www.postgresql.org/docs/17/sql-insert.html)；[MySQL 标识符](https://dev.mysql.com/doc/refman/8.4/en/identifiers.html)、[限定名](https://dev.mysql.com/doc/refman/8.0/en/identifier-qualifiers.html)、[ON DUPLICATE KEY UPDATE](https://dev.mysql.com/doc/refman/8.4/en/insert-on-duplicate.html)；[Oracle 标识符](https://docs.oracle.com/en/database/oracle/oracle-database/19/sqlrf/Database-Object-Names-and-Qualifiers.html)、[MERGE](https://docs.oracle.com/en/database/oracle/oracle-database/19/sqlrf/MERGE.html)；[SQL Server 标识符](https://learn.microsoft.com/en-us/sql/relational-databases/databases/database-identifiers)、[MERGE](https://learn.microsoft.com/en-us/sql/t-sql/statements/merge-transact-sql)；[达梦 DML](https://eco.dameng.com/document/dm/zh-cn/pm/insertion-deletion-modification.html)；[KingbaseES 基本元素](https://help.kingbase.com.cn/v8/development/sql-plsql/sql/datatype.html)、[MERGE 与 UPDATE](https://help.kingbase.com.cn/v8/development/sql-plsql/sql/SQL_Statements_10.html)。兼容入口沿用各自矩阵记录的语法边界，不将基础方言的语法自动推广到其他兼容模式。

## 矩阵统计与 session 回归

夹具包含 315 条 `status = "final"` 用例和 977 个独立 patch 检查项；34 条用例以及 47 个 patch 检查项含 bind occurrence 断言。32 条用例的期望 View 包含 statement 级 `query_graph.session`：5 条 schema/session 用例和 `PG-001` 至 `PG-027`；这 32 条用例均至少包含一个非空 session 投影。

View 校验采用 JSON 结构相等比较，对象键顺序和格式空白不参与比较；session 投影的 action、item scope、target kind、name 及 value 字段均属于比较范围。

## 可执行入口

- API 烟测：`tests/unit/test_api_smoke.c`
- API 矩阵测试：`tests/unit/test_api_case_matrix.c`
- CLI 批量夹具：`tests/cases/sql_batch_input.json`

## 已验证语句形态

| 用例 ID | 用例名称 | 语句形态 | 验证重点 |
| --- | --- | --- | --- |
| P001 | `select-basic` | `SELECT 1` | parse、View JSON、deparse |
| P002 | `select-filter` | `SELECT ... FROM ... WHERE ...` | 查询列、过滤列、表名提取 |
| P003 | `select-join` | `SELECT ... JOIN ... ON ... WHERE ...` | 多表 JOIN、查询列、关联列、条件列 |
| P004 | `select-cte` | `WITH ... SELECT ...` | CTE 名称、外层查询列、上游过滤列 |
| P005 | `insert-single-row` | `INSERT ... VALUES (...)` | 插入列、单行插入、deparse |
| P006 | `insert-multi-row` | `INSERT ... VALUES (...), (...)` | 多行插入、插入列、deparse |
| P007 | `insert-from-select` | `INSERT ... SELECT ... FROM ... WHERE ...` | 插入列、内层 SELECT、WHERE 提取 |
| P008 | `update-basic` | `UPDATE ... SET ... WHERE ...` | 更新列、条件列、表名提取 |
| P009 | `delete-conditional` | `DELETE ... WHERE ... AND ...` | 条件删除、多条件列提取 |
| P010 | `delete-in-list` | `DELETE ... WHERE ... IN (...)` | `IN` 条件、delete 谓词提取 |
| P011 | `drop-table` | `DROP TABLE ...` | DDL 分类、表名提取、deparse |
| P012 | `drop-view` | `DROP VIEW ...` | view DDL 分类、对象名提取 |
| P013 | `create-view` | `CREATE VIEW ... AS SELECT ...` | view 定义、内层 SELECT 提取 |
| P014 | `truncate-table` | `TRUNCATE TABLE ...` | truncate 节点识别、deparse |
| P015 | `comment-table` | `COMMENT ON TABLE ... IS ...` | comment 节点识别、deparse |
| P016 | `rename-table` | `ALTER TABLE ... RENAME TO ...` | rename 节点识别、对象名改写基础 |
| P017 | `alter-table-add-column` | `ALTER TABLE ... ADD COLUMN ...` | alter table 节点识别、列定义 deparse |
| P018 | `create-index` | `CREATE INDEX ... ON ... (...)` | index 节点识别、deparse |
| P019 | `drop-index` | `DROP INDEX ...` | drop index 节点识别、deparse |
| P020 | `explain-select` | `EXPLAIN SELECT ...` | explain 包裹查询解析、deparse |
| P021 | `copy-table` | `COPY ... FROM STDIN` | copy 节点识别、列名 deparse |
| P022 | `lock-table` | `LOCK TABLE ... IN ... MODE` | lock 节点识别、deparse |
| P023 | `call-procedure` | `CALL ...()` | call 节点识别、deparse |
| P024 | `do-block` | `DO $$ ... $$` | DO 代码块解析、deparse |
| P025 | `create-table-as` | `CREATE TABLE ... AS SELECT ...` | CTAS 节点识别、内层查询解析 |
| P026 | `transaction-begin-commit` | `BEGIN; COMMIT;` | 多语句事务计数、关键字提取 |
| P027 | `transaction-begin-insert-rollback` | `BEGIN; INSERT ...; ROLLBACK;` | 事务与 DML 混合解析 |
| P028 | `multi-statement-mixed` | `SELECT ...; INSERT ...` | 多语句计数、混合语句 deparse |
| P029 | `quoted-identifiers` | `SELECT "..."."..." FROM "..."` | 引号标识符保留、名称提取 |
| P030 | `literal-semicolon` | `SELECT ';' AS ...` | 字符串字面量中的分号处理 |
| P031 | `select-subquery-exists` | `SELECT ..., EXISTS (SELECT ...) FROM ...` | 子查询、`EXISTS`、多表提取 |
| P032 | `select-case-window` | `SELECT CASE ... OVER (...) FROM ...` | `CASE`、窗口函数、排序/分区列提取 |
| P033 | `select-union-order-limit` | `SELECT ... UNION ALL SELECT ... ORDER BY ... LIMIT ...` | `UNION ALL`、排序、limit deparse |
| P034 | `insert-on-conflict-update` | `INSERT ... ON CONFLICT ... DO UPDATE ... RETURNING ...` | 冲突处理、返回列、插入列提取 |
| P035 | `insert-returning` | `INSERT ... RETURNING ...` | returning 列、插入列提取；替换 returning target 为 `$1 AS echoed` 后精确验证 occurrence 从 0 变为 1 |
| P036 | `update-from-returning` | `UPDATE ... SET ... FROM ... WHERE ... RETURNING ...` | `UPDATE ... FROM`、返回列、条件列 |
| P037 | `delete-using-returning` | `DELETE ... USING ... WHERE ... RETURNING ...` | `DELETE ... USING`、返回列、多表提取 |
| P038 | `merge-basic` | `MERGE INTO ... USING ... WHEN ...` | merge 节点识别、关键字覆盖 |
| P039 | `savepoint-release` | `BEGIN; SAVEPOINT ...; RELEASE ...; COMMIT;` | savepoint 多语句事务解析 |
| P040 | `rollback-to-savepoint` | `BEGIN; SAVEPOINT ...; INSERT ...; ROLLBACK TO ...; COMMIT;` | savepoint 与 DML 混合解析 |
| P041 | `create-materialized-view` | `CREATE MATERIALIZED VIEW ... AS SELECT ...` | materialized view、内层 SELECT 提取 |
| P042 | `alter-table-drop-column` | `ALTER TABLE ... DROP COLUMN ...` | drop column 节点识别、deparse |
| P043 | `create-schema` | `CREATE SCHEMA ...` | schema DDL 分类、deparse |
| P044 | `drop-schema` | `DROP SCHEMA ...` | schema drop 分类、deparse |
| P045 | `grant-select` | `GRANT SELECT ON TABLE ... TO ...` | grant 节点识别、对象名提取 |
| P046 | `revoke-select` | `REVOKE SELECT ON TABLE ... FROM ...` | revoke 节点识别、对象名提取 |
| P047 | `analyze-table` | `ANALYZE ...` | analyze 节点识别、表名提取 |
| P048 | `vacuum-analyze-table` | `VACUUM ANALYZE ...` | vacuum/analyze 组合节点识别 |
| P049 | `postgresql-set-search-path` | `SET search_path TO ...` | 会话 schema 搜索路径输出和 value selector |
| P050 | `postgresql-set-schema` | `SET SCHEMA ...` | `SET SCHEMA` alias 反解析为 `search_path` |
| P051 | `postgresql-set-local-search-path` | `SET LOCAL search_path = ...` | 本地事务级 schema 搜索路径 |
| P052 | `postgresql-prepare-select` | `PREPARE ... AS SELECT ... $1` | PostgreSQL SQL 级 prepared statement、参数和查询对象提取 |
| P053 | `postgresql-execute-prepared` | `EXECUTE ...(...)` | PostgreSQL prepared statement 执行语句 |
| P054 | `postgresql-deallocate-prepare` | `DEALLOCATE PREPARE ...` | PostgreSQL prepared statement 释放语句 |
| P055 | `oracle-cli-dialect-q-quote` | Oracle `q'[...]'` | CLI `dialect` 字段和 Oracle q-quoted 字符串处理 |
| P056 | `sqlserver-cli-dialect-top-param` | SQL Server `TOP` + `@` 参数 | CLI `dialect` 字段和 SQL Server 方言输出处理 |
| P057 | `dameng-cli-dialect-set-schema-top` | 达梦 `SET SCHEMA` + `TOP` + bind | CLI `dialect` 字段和达梦方言输出处理 |
| P058 | `postgresql-select-dollar-params` | `SELECT ... WHERE ... = $1` | PostgreSQL `$n` 参数在查询条件中的解析、View 输出和反解析 |
| P059 | `postgresql-select-in-dollar-params` | `SELECT ... IN ($1, $2, $3)` | `IN` 条件中的多个 `$n` 参数 |
| P059A | `postgresql-select-between-dollar-params` | `BETWEEN $1 AND $2` | `BETWEEN` 条件中的多个 `$n` 参数和字段值关联 |
| P059B | `postgresql-select-not-in-dollar-params` | `NOT IN ($1, $2)` | 否定 `IN` 条件中的多个 `$n` 参数和字段值关联 |
| P059C | `postgresql-select-not-between-dollar-params` | `NOT BETWEEN $1 AND $2` | 否定 `BETWEEN` 条件中的多个 `$n` 参数和字段值关联 |
| P060 | `postgresql-select-limit-dollar-params` | `LIMIT $2 OFFSET $3` | 分页子句中的 `$n` 参数 |
| P061 | `postgresql-insert-dollar-params` | `INSERT ... VALUES ($1, $2, $3)` | 插入列和 `$n` 参数值列表 |
| P062 | `postgresql-insert-multi-row-dollar-params` | 多行 `INSERT ... VALUES` + `$n` | 多行参数化插入 |
| P063 | `postgresql-update-dollar-params` | `UPDATE ... SET ... WHERE ... = $n` | 更新列、条件列和 `$n` 参数 |
| P064 | `postgresql-delete-dollar-params` | `DELETE ... WHERE ... = $n` | 条件删除和 `$n` 参数 |
| P065 | `postgresql-prepare-insert` | `PREPARE ... AS INSERT ...` | prepared insert 语句和参数化值列表 |
| P066 | `postgresql-prepare-update` | `PREPARE ... AS UPDATE ...` | prepared update 语句和条件参数 |
| P067 | `postgresql-prepare-delete` | `PREPARE ... AS DELETE ...` | prepared delete 语句和条件参数 |
| P068 | `postgresql-execute-prepared-with-args` | `EXECUTE ...(...)` | prepared statement 执行参数 |
| P069 | `postgresql-deallocate-all` | `DEALLOCATE ALL` | 释放所有 prepared statements |
| P070 | `postgresql-view-direct-column` | `SELECT name FROM ...` | SELECT 直接输出列、`query_graph` target 和空 `target_path` |
| P071 | `postgresql-view-star-qualified-star` | `SELECT *, alias.* FROM ...` | 未限定星号、限定星号和输出项归属 |
| P072 | `postgresql-view-functions-and-args` | `SELECT function(column, ...) FROM ...` | 函数输出 `target_path`、函数名和参数序号 |
| P073 | `postgresql-view-expressions-and-case` | `SELECT expression, CASE ... FROM ...` | 表达式输出 `target_path`、操作符和 `CASE` 输出归属 |
| P074 | `postgresql-view-group-having-order` | `GROUP BY ... HAVING ... ORDER BY ...` | 非输出子句字段的 `query_graph` clause 和空 `target_path` |
| P075 | `postgresql-view-distinct-nested-functions` | `SELECT DISTINCT LOW(UPPER(...)) FROM ...` | `DISTINCT` 关键字和从外到内的嵌套函数 `target_path` |
| P076 | `postgresql-view-join-on` | `JOIN ... ON ... WHERE ...` | JOIN/ON 字段、WHERE bind 和表字段归属 |
| P077 | `postgresql-view-window-array-row-tests` | 窗口、数组、ROW、布尔/NULL 表达式 | 窗口函数、复合表达式和只读子句的 `target_path` |
| P078 | `postgresql-view-bind-values` | `UPDATE ... SET ... WHERE ... = $n` | PostgreSQL bind 字段、空 value 和 update/where 子句归属 |
| P079 | `postgresql-view-not-like-bind` | `NOT LIKE $n` | 否定 LIKE 的字段级 operator、关键字和 bind 归属 |
| P080 | `postgresql-view-not-ilike-bind` | `NOT ILIKE $n` | 否定 ILIKE 的字段级 operator、关键字和 bind 归属 |
| P081 | `postgresql-view-not-similar-bind` | `NOT SIMILAR TO $n` | 否定 SIMILAR TO 的字段级 operator、关键字和 bind 归属 |
| P082 | `postgresql-create-table-if-not-exists-types` | `CREATE TABLE IF NOT EXISTS ...` | 条件建表、常见数据类型和表名提取 |
| P083 | `postgresql-insert-without-column-list` | `INSERT INTO ... VALUES ($1, $2, $3)` | 无列名插入、行 cell、位置 bind 和空列名输出 |
| P084 | `postgresql-update-in-not-in-conditions` | `UPDATE ... SET ... WHERE ... IN ... NOT IN ...` | SET bind、集合条件和否定集合条件 |
| P085 | `postgresql-select-rich-where` | `IS NOT NULL` + `BETWEEN` + `LIKE` | 复杂 WHERE 条件、范围参数和模式匹配参数 |
| P086 | `postgresql-select-derived-table-filter` | 派生表 + 外层过滤 | 派生表字段、内外层 WHERE 和 bind 归属 |
| P087 | `postgresql-select-scalar-subquery` | SELECT 标量子查询 | 投影子查询、相关字段和外层 WHERE bind |
| P088 | `postgresql-select-intersect` | `INTERSECT` | 集合操作、两侧表名和输出列 |
| P089 | `postgresql-create-view-join-aggregate` | JOIN 聚合视图 | 视图定义、JOIN 条件和 GROUP BY 聚合 |
| P090 | `postgresql-select-order-by-ordinal` | `ORDER BY 1` | 数字排序项和投影顺序相关语法 |
| P091 | `postgresql-select-quoted-mixed-identifiers` | 双引号混合大小写 / 空格标识符 | 特殊标识符、查询列和 WHERE bind |
| P092 | `postgresql-dollar-quoted-string-global-bind-position` | dollar-quoted 字符串 + `$n` 参数 | dollar-quoted 字符串内部占位符样式文本不参与 bind 全局计数 |
| P093 | `postgresql-multi-statement-global-bind-position` | 多 `UPDATE` + `MERGE` + `CALL` 中的 `$n` | 按全文顺序保留重复 `$4`/`$7`，排除注释中的 `$90`；复杂 patch 覆盖子查询、CAST、CASE、`LIMIT/OFFSET`、JSONB 操作符和保护区，并精确校验删除/插入后重编号 |
| P094 | `postgresql-select-nested-derived-query-graph` | 嵌套派生表 + 输出别名 | 派生表字段向内层真实表字段的 `query_graph` 来源链路 映射和 `output_name` |
| P095 | `postgresql-select-reference-001` | SELECT 参考用例 001 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P096 | `postgresql-select-reference-004` | SELECT 参考用例 004 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P097 | `postgresql-select-reference-005` | SELECT 参考用例 005 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P098 | `postgresql-select-reference-007` | SELECT 参考用例 007 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P099 | `postgresql-select-reference-009` | SELECT 参考用例 009 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P100 | `postgresql-select-reference-011` | SELECT 参考用例 011 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P101 | `postgresql-select-reference-013` | SELECT 参考用例 013 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P102 | `postgresql-select-reference-015` | SELECT 参考用例 015 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P103 | `postgresql-select-reference-017` | SELECT 参考用例 017 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P104 | `postgresql-select-reference-018` | SELECT 参考用例 018 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P105 | `postgresql-select-reference-019` | SELECT 参考用例 019 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P106 | `postgresql-select-reference-020` | SELECT 参考用例 020 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P107 | `postgresql-select-reference-021` | SELECT 参考用例 021 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P108 | `postgresql-select-reference-030` | SELECT 参考用例 030 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P109 | `postgresql-select-reference-031` | SELECT 参考用例 031 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P110 | `postgresql-select-reference-032` | SELECT 参考用例 032 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P111 | `postgresql-select-reference-034` | SELECT 参考用例 034 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P112 | `postgresql-select-reference-035` | SELECT 参考用例 035 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P113 | `postgresql-select-reference-036` | SELECT 参考用例 036 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P114 | `postgresql-select-reference-037` | SELECT 参考用例 037 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P115 | `postgresql-select-reference-038` | SELECT 参考用例 038 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P116 | `postgresql-select-reference-039` | SELECT 参考用例 039 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P117 | `postgresql-select-reference-040` | SELECT 参考用例 040 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P118 | `postgresql-select-reference-041` | SELECT 参考用例 041 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P119 | `postgresql-select-reference-042` | SELECT 参考用例 042 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P120 | `postgresql-select-reference-043` | SELECT 参考用例 043 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P121 | `postgresql-select-reference-046` | SELECT 参考用例 046 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P122 | `postgresql-select-reference-047` | SELECT 参考用例 047 | 文档示例的标准 SELECT/子查询/JOIN/集合查询解析和 View JSON 结构 |
| P123 | `postgresql-select-nested-join-derived-query-graph` | 嵌套 JOIN 中的派生表 | 复杂 FROM/JOIN 下派生表对象枚举、`query_graph` 来源链路 和 `output_name` |
| P124 | `postgresql-select-unqualified-multi-table-scope` | 多表作用域中的未限定字段 | 未限定字段只输出一次，并归属到 `statement` 对象，避免多个表下出现相同 selector |
| P125 | `postgresql-select-union-derived-scope` | UNION 两侧派生表 + `SELECT *` | 派生表字段 occurrence 唯一输出，`query_graph` 来源链路 分别指向对应内层 `*` 来源 |
| P126 | `postgresql-field-match-kind-direct-and-expression` | 直接字段条件 + 函数包裹字段条件 | `query_graph.values[].field_match_kind` 区分 `direct_field` 和 `expression_field` |
| P127 | `postgresql-expression-field-case-expression-value` | CASE 返回字段再与参数比较 | CASE 表达式字段输出 `expression_field` value 关系 |
| P128 | `postgresql-expression-field-multi-field-expression-value` | 多字段表达式与参数比较 | 表达式内字段分别保留 `expression_field` value 关系 |
| P129 | `postgresql-expression-field-value-side-expression` | 字段与值侧表达式比较 | 值侧函数、运算、CAST 输出 `kind=expression`，不暴露 direct bind |
| P130 | `postgresql-expression-field-dml-expression-values` | INSERT/UPDATE 表达式赋值 | DML cell/assignment 输出 `kind=expression` |
| P131 | `postgresql-update-bind-rhs-crypto-source` | `UPDATE ... SET protected = $n` | UPDATE SET 右值为 bind 的保护字段来源表达，可用于后续结构化备份列插入和 literal 改写 |
| P132 | `postgresql-update-multiple-bind-rhs-crypto-source` | `UPDATE ... SET protected1 = $n, protected2 = $n` | 多个保护字段的 SET bind、字段归属和全局 bind 序号 |
| P133 | `postgresql-like-escape-literal` | `LIKE 'A!_%' ESCAPE '!'` | 显式字面量 ESCAPE 输出到 `values[].like_escape` |
| P134 | `postgresql-not-like-escape-bind` | `NOT LIKE $1 ESCAPE $2` | pattern bind 与 escape bind 独立输出，escape bind 保留全局序号 |
| P135 | `postgresql-ilike-escape-bind` | `ILIKE $1 ESCAPE $2` | PostgreSQL `ILIKE` 的 ESCAPE 结构化输出 |
| P136 | `postgresql-like-without-explicit-escape` | `LIKE $1` | 无显式 ESCAPE 时不输出 `like_escape` |
| P138 | `postgresql-update-from-source-field-graph` | `UPDATE ... SET target = source.column FROM ...` | UPDATE FROM 赋值右侧真实表来源字段输出 `source_field`，WHERE 字段对比输出 `right_field` |
| P139 | `postgresql-insert-select-source-block-graph` | `INSERT ... SELECT ... FROM ...` | INSERT SELECT 的目标列、来源块和来源字段链路 |
| P140 | `postgresql-merge-source-target-graph` | `MERGE INTO ... USING ...` | MERGE 的 source/target 字段链路和来源字段表达 |
| P141 | `postgresql-listen-notify-unlisten` | `LISTEN` / `NOTIFY` / `UNLISTEN` | PostgreSQL 通知语句解析、反解析和空 query graph |
| P142 | `postgresql-create-drop-extension` | `CREATE EXTENSION` / `DROP EXTENSION` | 扩展对象 DDL 解析、反解析和 utility 语句输出 |
| P143 | `postgresql-regexp-like-function-predicate` | `regexp_like(name, $1)` | 函数谓词复用 `fields/values/predicates` 输出字段、bind 和 expression predicate |
| P144 | `postgresql-select-alias-order-by-lineage` | `SELECT u.email AS e ... ORDER BY u.email` | SELECT 输出 alias 保留 base field lineage，ORDER BY 字段独立归属 |
| P145 | `postgresql-select-or-predicate-order-by-lineage` | `WHERE field = $n OR field = $n ORDER BY ...` | OR 谓词树保留两个比较子节点、bind 和独立 ORDER BY 字段归属 |
| P146 | `postgresql-national-string-literal` | `SELECT ..., N'...' ... WHERE ... = n'...'` | PostgreSQL national 字符串公开输出保留 `N` 前缀，普通字符串不受影响 |
| P147 | `postgresql-national-string-duplicate-literal` | `'same'` 与 `N'same'` 同时出现 | 同文本普通字符串和 national 字符串按 literal 序号分别恢复 |
| P148 | `postgresql-merge-multiple-conditional-insert-branches` | 两个带条件的 `WHEN NOT MATCHED ... INSERT` | MERGE 分支顺序、条件原文、分支列/行坐标、字段/bind/表达式 cell 和全局 bind 序号 |
| P149 | `postgresql-merge-by-source-and-omitted-insert-columns` | BY TARGET INSERT、带条件的 MATCHED UPDATE、BY SOURCE DELETE | 三种 MERGE action/match、绝对分支序号、省略目标列列表的 INSERT 行及各分支内容 |
| P150 | `postgresql-direct-field-coalesce-expression-value` | 字段与 `COALESCE($1, 'x')` 比较 | 谓词通过单个 `direct_field` expression value 关联值侧表达式，内部 bind 与 literal 不提升 |
| P151 | `postgresql-direct-field-case-expression-value` | 字段与参数化 CASE 表达式比较 | CASE 整体作为单个 `direct_field` expression value 与谓词关联，内部 bind 与 literal 不提升 |
| P152 | `postgresql-direct-field-array-expression-value` | 字段与 `ARRAY[$1, $2]` 比较 | ARRAY 构造整体作为单个 `direct_field` expression value 与谓词关联，内部 bind 不提升 |
| P153 | `postgresql-having-or-count-expression-predicates` | `HAVING COUNT(*) > $1 OR COUNT(id) >= 2` | HAVING 保留 OR 子节点顺序；`COUNT(*)` 关联独立 bind 且不生成字段，`COUNT(id)` 关联表达式字段与 literal；3 个 patch 精确反解析 |
| P154 | `postgresql-not-in-subquery-membership` | `field NOT IN (SELECT ... WHERE ... = $1)` | 外层保留 `NOT` 布尔节点及 `IN` membership 子谓词，内层 block、字段、bind 和 predicate 独立归属；6 个 patch 覆盖两层字段、关系、target、插入 target 与 bind |
| P155 | `postgresql-having-function-null-test` | `HAVING SUM(amount) IS NOT NULL AND COUNT(*) > $1` | HAVING 保留 AND 子节点顺序；复合函数 NULL 测试输出 operator-only expression predicate，不任意绑定内部字段或生成 NULL value；COUNT bind 独立归属，4 个 patch 精确验证 |
| P156 | `postgresql-select-target-fragment-splice-first` | 三输出项 SELECT 的首项替换为两个双引号输出项 | 多输出项 replacement 在原位置展开，后续 target 顺序及 WHERE 字段、bind 归属保持不变；独立 insert patch 验证列表位置 |
| P157 | `postgresql-relation-patch-qualified-shadowed-correlation` | 无别名 schema-qualified 外层关系与内层同名 alias | View 将相关外层三段字段归属到外层关系；关系 patch 同步更新外层限定星号、直接字段和相关字段，内层 alias 及其字段保持不变 |
| P158 | `postgresql-relation-patch-two-part-window-qualifiers` | 同一关系字段覆盖 SELECT、窗口、GROUP BY、HAVING 和 ORDER BY | 单段关系替换为双引号两段路径时，所有已绑定限定符按原深度使用新路径尾段；字段及插入 target patch 独立验证 |
| P159 | `postgresql-data-modifying-cte-delete-multi-reference` | DELETE CTE 的 `RETURNING` 结果被外层 JOIN 重复引用 | 单个 DELETE DML 根、唯一结果块及两处 CTE relation 共享 `source_block`；2 个独立 patch 覆盖结果项替换与插入 |
| P160 | `postgresql-data-modifying-cte-update-delete-root` | UPDATE CTE + 顶层 DELETE | 顶层 DELETE 为 D0、UPDATE CTE 为 D1 子节点；UPDATE `RETURNING` 结果块供 DELETE `USING` relation 引用，2 个独立 patch 精确验证 D1 结果列表 |
| P161 | `postgresql-data-modifying-cte-two-deletes-side-effect` | 无 `RETURNING` 的 DELETE CTE + 有 `RETURNING` 的同级 DELETE CTE | 两个 SELECT-root DML 按声明顺序保持独立根；无结果的 D0 仍保留副作用语义，D1 单独提供结果块；2 个独立 patch 验证 D1 结果列表 |
| P162 | `postgresql-data-modifying-cte-sibling-lineage` | INSERT CTE 的 `RETURNING` 驱动同级 UPDATE CTE | D0 INSERT 与 D1 UPDATE 保持独立根和独立结果块，UPDATE 赋值通过 `source_field`/`source_target` 指向 INSERT 的 `payload`；3 个独立 patch 覆盖两个 DML ordinal 及结果项插入 |
| P163 | `postgresql-data-modifying-cte-merge-returning` | 带 UPDATE、INSERT 分支及 `RETURNING` 的 MERGE CTE | MERGE D0 的 target/source relation、ON 谓词、分支赋值与 INSERT 行、结果块、`RETURNING t.*` 的 `target_after` 来源及外层 CTE `source_block`；2 个独立 patch 覆盖结果项替换与插入 |
| P164 | `postgresql-data-modifying-cte-update-compound-rhs` | UPDATE CTE 中无别名关系参与的复合赋值右值 | assignment 通过 `rhs_fields` 和 `rhs_values` 归属来源字段、bind 与 literal；source/target relation patch 同步更新 RHS、WHERE、RETURNING 限定符，外层 target 插入保持独立 |
| P165 | `postgresql-on-conflict-compound-rhs` | `ON CONFLICT DO UPDATE` 中的复合赋值右值 | `EXCLUDED` 字段、目标表字段、bind 与 literal 均归属同一 assignment；目标关系 alias 在 relation replacement 后保持稳定，并精确验证 RETURNING target 插入 |
| P166 | `postgresql-merge-matched-delete-action` | 带条件的 matched DELETE、matched UPDATE 和 not-matched INSERT | DELETE 作为独立 `WHEN MATCHED ... THEN DELETE` 分支，三个分支保持绝对顺序与各自 selector；3 个独立 patch 覆盖 DELETE 分支条件、UPDATE assignment 和 INSERT cell 替换 |
| P167 | `postgresql-on-conflict-assignment-list-contract` | 根 `INSERT ... ON CONFLICT DO UPDATE SET` 双赋值 | `assignment[A]` 按序定位冲突更新项；插入、整项替换和删除 3 个 patch 精确反解析 |
| P168 | `postgresql-data-modifying-cte-update-assignment-list-contract` | data-modifying CTE 中的嵌套 `UPDATE` 双赋值 | `assignment[D][A]` 以 0 基 DML 序号定位嵌套赋值；3 个 assignment patch 保持 `RETURNING` 和外层查询 |

## Query Graph 引号别名合同

`relations[].alias_quoted_identifier` 仅在 relation alias 使用双引号定界时为 `true`。`targets[].output_quoted_identifier` 在 output name 来自双引号显式别名，或无显式别名时继承双引号字段名时为 `true`；View JSON 不输出值为 `false` 的键。

| 用例 ID | 用例名称 | 语句形态 | 验证重点 |
| --- | --- | --- | --- |
| P169 | `postgresql-quoted-relation-alias-and-target-output-contract` | 双引号 relation/派生表 alias 与 output name | 两个引号标志、字段名继承及 2 个 output alias patch |

## MERGE INSERT 独立列值改写

| 用例 ID | 用例名称 | 语句形态 | 验证重点 |
| --- | --- | --- | --- |
| P170 | `postgresql-merge-omitted-insert-column-value-independent` | 省略目标列列表的 `WHEN NOT MATCHED THEN INSERT VALUES (...)` | 省略状态仍输出 `target_list_selector`；3 个独立 patch 分别验证 column-only 物化列列表、value-only 追加 cell 和现有 `merge_insert_cell` 替换；与既有 paired 模式共同覆盖 `insert_column` 三态合同 |

## Query Graph 分段引号标识合同

relation 的限定名按段记录引号状态：`database_quoted_identifier`、`schema_quoted_identifier`、既有的 object `quoted_identifier`，以及存在 database link 时的 `link_quoted_identifier`；DML 目标列使用 `dml_column.quoted_identifier`。每个标志只描述对应名称段，未定界或不存在的段不输出该键，不能由名称大小写推断。PostgreSQL 用例不包含 database link，因此 `link_quoted_identifier` 不适用；公共 C 结构的批量、clone、patch 后 fresh View 生命周期由 `tests/unit/test_identifier_spelling.c` 验证。

| 用例 ID | 用例名称 | 语句形态 | 验证重点 |
| --- | --- | --- | --- |
| P171 | `postgresql-quoted-identifier-segment-and-dml-column-inventory` | 6 条语句覆盖三段 relation、普通 INSERT、UPDATE、DELETE、MERGE INSERT 与 `DEFAULT VALUES` | `database_quoted_identifier`、`schema_quoted_identifier`、普通/分支 `dml_column.quoted_identifier` 的 quoted/unquoted 同名对照；4 个独立 patch 验证 relation 分段重算、MERGE 列替换及 paired 列插入后标志重算 |

## DDL Query Graph relation 合同

DDL 的 relation 进入 `kind = "ddl"` 根 block，并通过 `ddl_role = "target"|"reference"` 区分操作目标与约束、继承、模板或分区引用。查询支撑型 DDL 的 target 使用 `source_block` 指向独立 SELECT block；DROP 多对象 target 保留完整分段引号标志，但当前没有 relation selector。relation 数组顺序不作为角色判断依据。

| 用例 ID | 用例名称 | 语句形态 | 验证重点 |
| --- | --- | --- | --- |
| P172 | `postgresql-ddl-relation-direct-inventory` | CREATE/ALTER TABLE、INDEX、DROP/TRUNCATE、RENAME，含 FK、LIKE、INHERITS 和多对象 DROP | DDL block、target/reference role、完整分段引号标志、DROP 无 selector 边界及 8 个 relation patch |
| P173 | `postgresql-ddl-relation-query-backed-inventory` | CREATE VIEW、CTAS、CREATE MATERIALIZED VIEW | DDL target 与 SELECT source 分块，target `source_block` 连接来源查询，3 个 target/source relation patch |
| P174 | `postgresql-ddl-relation-partition-operations` | ATTACH / DETACH PARTITION | 被修改表为 target、分区表为 reference，3 个 relation patch |
| P175 | `postgresql-ddl-relation-select-into` | `SELECT ... INTO target FROM source` | DDL target block、SELECT source block、`source_block` 及 2 个 relation patch |
| P176 | `postgresql-ddl-relation-foreign-table-and-exact-drop-spelling` | CREATE/ALTER/RENAME/DROP FOREIGN TABLE 与 quoted/unquoted 同名 DROP target | foreign-table target 生命周期、1 个 relation patch、`if` 标识符边界，以及 U& identifier/`UESCAPE` 后续目标的精确分段状态 |

## CTE 显式列名 ordinal 合同

以下 final 用例验证 CTE 显式列名的 ordinal 映射与明确边界。

| 用例 ID | 用例名称 | 语句形态 | 验证重点 |
| --- | --- | --- | --- |
| P177 | `postgresql-cte-explicit-column-ordinal-inventory` | 普通 SELECT CTE，覆盖完整列名列表、短列表、quoted/unquoted 名称与重复 CTE 引用 | 可枚举 source targets 按 ordinal 使用显式 CTE 名称；短列表只覆盖前缀，剩余 target 保留内层名称；quoted 状态来自 CTE 列名 token；重复引用共享同一 `source_block`；1 个 relation patch |
| P178 | `postgresql-cte-explicit-column-dml-source-target` | SELECT CTE 与 data-modifying UPDATE CTE 分别驱动外层 UPDATE | CTE 名称按 ordinal 覆盖 SELECT/RETURNING source targets，两个外层 assignment 均通过 `source_field` 和 `source_target = 1` 指向 `masked_title`；2 个 relation patch |
| P179 | `postgresql-cte-explicit-column-set-recursive-boundary` | `UNION ALL` CTE 与递归 `UNION ALL` CTE | SET 结果 block 当前没有可一一覆盖的直接 targets；保留 branch targets、set 结构及 CTE `source_block`，不伪造 ordinal target；1 个 relation patch |
| P180 | `postgresql-cte-explicit-column-star-boundary` | 显式两列名称包裹单个 `SELECT *` target | 不展开 `*`，不将两个显式名称强行绑定到一个 star target；外层字段继续关联 CTE relation；1 个 relation patch |

## INSERT VALUES 回归：bind 与表达式混合

`PG-BM001` 至 `PG-BM010` 是 PostgreSQL prepared statement、扩展查询协议或驱动模板语境下的 INSERT 输入；这里的 `$n` 表示外部提供的位置参数。这些位置参数必须通过支持的 prepare/bind 流程提供，不能直接通过 simple Query 协议执行。

每条用例逐个校验 VALUES 单元格的 `row`、`column`、`kind` 和 `selector`。直接 bind 单元格还校验 `bind_key`、`bind_kind`、`bind_sql`、`bind_position`；表达式内部的 bind 按当前公开契约不直接挂到单元格上，而由其后的直接 bind 全局 `bind_position` 验证已计入扫描顺序。时间函数名不得出现在 `query_graph.fields[].column` 中。

| 用例 ID | VALUES 形态 | 验证重点 |
| --- | --- | --- |
| `PG-BM001` | 三个直接 bind + 末尾 `CURRENT_TIMESTAMP` | 连续直接 bind 与尾部时间表达式 |
| `PG-BM002` | `now()` 在首位 + 三个直接 bind | 表达式位于首列 |
| `PG-BM003` | `$1`、`CAST($2 AS text)`、`$3`、`clock_timestamp()` | bind 与表达式交错，嵌套 bind 参与全局计数 |
| `PG-BM004` | 直接 bind、`NULL`、`now()`、直接 bind | literal 与时间表达式混合 |
| `PG-BM005` | 直接 bind、独立 `DEFAULT`、`CURRENT_TIMESTAMP`、直接 bind | `DEFAULT` 仅作为独立 VALUES 单元格 |
| `PG-BM006` | 直接 bind、字符串 literal、`clock_timestamp()`、直接 bind | literal、表达式与 bind 混合 |
| `PG-BM007` | `$1`、`COALESCE($2, 'fallback')`、`CURRENT_TIMESTAMP`、`$3` | COALESCE 内嵌 bind 与后续全局位置 |
| `PG-BM008` | `$1`、包含 `$2` 的 `CASE` 表达式、`now()`、`$3` | CASE 表达式内 bind 与后续全局位置 |
| `PG-BM009` | 三行 VALUES，bind 与表达式位置逐行变化 | 跨行 cell 坐标及连续全局 bind 位置 |
| `PG-BM010` | schema-qualified quoted identifiers、非常规空白、三个直接 bind + 时间表达式 | 引号标识符、原始空白及末尾表达式 |

## 方言 CLI 补充用例

| 用例 ID | 用例名称 | 输入 | 验证重点 |
| --- | --- | --- | --- |
| VCLI001 | `vastbase-oracle-cli-current-schema` | `ALTER SESSION SET CURRENT_SCHEMA=APP` | `vastbase-oracle` CLI 方言名称、`ALTER SESSION` 结构化输出和反解析 |
| VCLI002 | `vastbase-mysql-cli-limit-binds` | ``SELECT `id` FROM `users` ORDER BY `id` LIMIT ?, ?`` | `vastbase-mysql` CLI 方言名称、反引号标识符和 comma LIMIT bind |
| VCLI003 | `vastbase-postgresql-cli-positional-binds` | `SELECT id FROM public.users WHERE id = $1` | `vastbase-postgresql` CLI 方言名称和 PostgreSQL positional bind |
| VCLI004 | `vastbase-sqlserver-cli-top-bind` | `SELECT TOP (5) [id] FROM [dbo].[users] WHERE [id] = @id` | `vastbase-sqlserver` CLI 方言名称、方括号标识符、`TOP` 和 named bind |

## 覆盖边界

本矩阵只列出可成功解析并具有最终 View 与 patch 期望的用例。解析失败路径由独立单元测试维护，不在该 fixture 中登记。

新增回归用例必须同步更新 `tests/cases/sql_batch_input.json` 和本矩阵。

## Predicate RHS expression

以下用例覆盖 `query_graph.expressions[]` 与参数级 patch；predicate 通过 `right_expression` 关联 RHS，`values[]` 保留既有条目但不复制 expression 索引，RHS 原本没有 value 时不合成占位 value。

| 用例 ID | 用例名称 | 验证重点 |
| --- | --- | --- |
| `P181` | `postgresql-predicate-expression-like-concat-mixed-args` | LIKE RHS 函数根及 literal/bind/field/nested function 参数 |
| `P182` | `postgresql-predicate-expression-on-having-functions` | ON/HAVING 两个 RHS 根的顺序、独立替换与归属 |
| `P183` | `postgresql-predicate-expression-nested-and-opaque-args` | nested function 与 operator/ARRAY/CASE opaque 边界 |
| `P184` | `postgresql-predicate-expression-variadic-argument-mutations` | 零/一/二参数及替换、头中尾插入、删除至零参数 |
| `P185` | `postgresql-predicate-expression-comment-surface-bind-renumber` | 注释表面、bind 重编号与 patch 后 fresh View |
| `P186` | `postgresql-predicate-expression-reverse-rhs-bind-field` | 左侧 bind value 与右侧 field/function 并存，predicate 保留 `value`/`right_field` 并增加 `right_expression` |

## 国别字符串的 typed literal 替换

`*-national-typed-*` 用例验证：原 SQL 中的 `N'张三'` 经 `SQLPARSER_LITERAL_KIND_STRING` 替换为 `芨鏖` 后，输出应为 `N'芨鏖'`。未修改字面量的前缀保持不变，普通字符串不自动增加 `N`；同内容的普通字符串和国别字符串按各自位置区分。

JSON patch 使用 `"literal": {"kind": "string", "string_value": "芨鏖"}` 表示原有 `patch.literal` 调用，`string_value` 只含内容，不含 SQL 引号或前缀。该形式仅用于 `replace`，与 SQL 片段字段 `value` 互斥；显式 SQL 片段仍按其自身前缀处理。每个 patch 从原 SQL 独立解析并单次执行，不累积前一个 patch 的修改。

| 夹具 | 新增用例 | 独立 patch |
| --- | ---: | ---: |
| `sql_batch_input.json` | 21 | 60 |
| `mysql_dialect_input.json` | 19 | 56 |
| `oracle_dialect_input.json` | 22 | 61 |
| `sqlserver_dialect_input.json` | 25 | 67 |
| `vastbase_mysql_dialect_input.json` | 19 | 56 |
| `vastbase_sqlserver_dialect_input.json` | 25 | 67 |
| `kingbase_oracle_dialect_input.json` | 22 | 61 |
| `kingbase_mysql_dialect_input.json` | 19 | 56 |
| `kingbase_postgresql_dialect_input.json` | 21 | 60 |
| `kingbase_sqlserver_dialect_input.json` | 22 | 62 |

覆盖 INSERT VALUES/SELECT、UPDATE、SELECT、DELETE、WHERE/IN、函数参数、CASE、JOIN、HAVING、ORDER BY、CTE、子查询、UNION、DDL 默认值与 CHECK、视图，以及中文、ASCII、空字符串、嵌入单引号、同值替换和重复值定位。selector 覆盖 literal、where_literal、value、insert_cell、assignment、expression_arg 及适用方言的 MERGE assignment/cell。全部条目为可执行的 `final` 正例，SQL 预期保留正确前缀。

语法依据与范围：

`insert-mixed` 还验证反斜杠与单引号同时出现的新值，要求改写后内容和 `N` 前缀均保持正确；PostgreSQL 不得将生成的转义字符串前缀与 `N` 拼接为 `EN` 或 `NE`。

- SQL Server：[Unicode 常量](https://learn.microsoft.com/en-us/sql/t-sql/data-types/constants-transact-sql?view=sql-server-ver17)、[OUTPUT](https://learn.microsoft.com/en-us/sql/t-sql/queries/output-clause-transact-sql?view=sql-server-ver17)。使用大写 `N`，包含 INSERT 后接 SELECT 和 UPDATE OUTPUT 的复现场景。
- Oracle：[Literals](https://docs.oracle.com/en/database/oracle/oracle-database/19/sqlrf/Literals.html)、[MERGE](https://docs.oracle.com/en/database/oracle/oracle-database/19/sqlrf/MERGE.html)。常量 SELECT 带 `FROM dual`；`nq'[...]'` 替换后允许规范为 `N'...'`，但不能变成普通字符串。
- MySQL：[String Literals](https://dev.mysql.com/doc/refman/8.0/en/string-literals.html)。`N` 表示 national character set；本组 MySQL 形态不包含 MERGE。
- PostgreSQL：[官方词法规则](https://github.com/postgres/postgres/blob/REL_16_STABLE/src/backend/parser/scan.l)、[MERGE](https://www.postgresql.org/docs/16/sql-merge.html)。词法规则明确识别 national character string；此处不将其含义等同于 SQL Server 的 Unicode 类型。
- KingbaseES Oracle/MySQL/PostgreSQL：[常量章节](https://help.kingbase.com.cn/v8/development/sql-plsql/sql/datatype.html)规定 `N`/`n` 及 NQ 组合；[MERGE 语法](https://help.kingbase.com.cn/v8/development/sql-plsql/sql/SQL_Statements_10.html)要求 `ON (...)`。NQ 用例只放在 Oracle 兼容入口。
- KingbaseES SQLServer：[V9R4C12 Unicode 常量](https://help.kingbase.com.cn/v9.4.12/development/application-develop-guide/reference/sqlserver/basic_element/constant.html)、[MERGE](https://help.kingbase.com.cn/v9.4.12/development/application-develop-guide/reference/sqlserver/statement/general/merge.html)。本组不套用 SQL Server 的 OUTPUT 用例。
- Vastbase MySQL：[官方修复记录 1055177](https://docs.vastdata.com.cn/zh_CN/VastbaseG100/V3.0.8/1/88507de13b814447b608edc6c503d3d1)明确给出该模式的 `SELECT N'123456789'` 语法。
- Vastbase SQL Server：[image 类型示例](https://docs.vastdata.com.cn/zh_CN/VastbaseG100/V3.0.8/1/57b0255f7b8c4d7791bc4aae4b25b4e4)明确使用 `N'...'`；[OUTPUT](https://docs.vastdata.com.cn/zh_CN/VastbaseG100/V3.0.8/1/a482bf3c5623448db422577f53fd82cf)和 [MERGE](https://docs.vastdata.com.cn/zh_CN/VastbaseG100/V3.0.8/1/28e5cb385a954b028d5f711623670726)分别限定返回子句与 `ON (...)` 形态。

达梦、Vastbase Oracle/PostgreSQL 未纳入本组 N 前缀用例：尚缺对应方言或兼容模式的直接官方语法依据。这不表示服务端不支持，也不以解析器接受输入代替服务端语法验证。
