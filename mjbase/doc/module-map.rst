.. _module-map:

mjbase 模块地图
===============

状态：定稿。源码在 ``src/mjbase``\ ，共 17 个模块目录（analysis / asm / ast / expr / hierarchy / jar / jasm / log / mapping / model / pass / plugin / project / reference / renamer / spi / util），另有 keys 顶层键面与 util / utf8_text 根头文件。下表按依赖分层自地基向上排列，每个模块一条：职责、关键头文件、主要消费方。跨模块的数据模型与契约在各条目内以 :ref: 指向对应规格。

1. 地基
-------

.. list-table::
   :header-rows: 1
   :widths: auto

   * - 模块
     - 职责
     - 关键头文件
     - 主要消费方
   * - keys
     - KeyPool 驻留池 + ClassKey/MemberKey/MemberKeyHash；跨类身份原语
     - ``keys.hpp``
     - analysis、asm/analyzer、asm/classpath、asm/remapper、ast、hierarchy、jasm、pass、reference、renamer、spi
   * - util 根头
     - 内部名/描述符纯视图函数 + isLibraryClass
     - ``util.hpp``
     - asm/classpath、ast
   * - utf8_text 根头
     - Utf8String 家族与 std::string 之间的桥接助手（refOf / toStd / copyOf / utf8Ref），只依赖 libca
     - ``utf8_text.hpp``
     - mapping、model、pass、renamer、project；analysis（semantic_fp）
   * - util 叶件
     - pair/span/triple/time_util/annotation_depth 等只依赖 libca 的小件；json_slots：JSON 槽位读取的通用校验与诊断构造面，按诊断类型参数化，纯头文件；hex：字节序列与十六进制文本互转；cp_utf8：常量池 Utf8 条目的查重追加（libjbc findUtf8 与 addUtf8 的配对）；access_flags：JVM 访问标志位常量，同一位在不同位置含义不同时两个名字都给；classfile_utf8：常量池 modified UTF-8 的边界转换（与标准 UTF-8 互转、UTF-16 码元序列编码）；attr_slot：属性槽表按名查找，名字按池内文本比较；descriptor：描述符只读拆解（跳过字段类型、参数条目的类别与槽宽、参数类型序列）
     - ``util/json_slots.hpp``、``util/hex.hpp``、``util/cp_utf8.hpp``、``util/access_flags.hpp``、``util/classfile_utf8.hpp``、``util/attr_slot.hpp``、``util/descriptor.hpp`` 及 ``util/``\ 下其余头文件
     - asm/remapper（annotation_depth、cp_utf8、classfile_utf8、attr_slot）、ast（annotation_depth）；spi（time_util、cp_utf8、attr_slot）；mapping、renamer、project（json_slots）；analysis、mapping、project、reference（hex）；pass（cp_utf8）；analysis、asm、hierarchy、jasm、pass、project、reference（access_flags）；jasm、pass（classfile_utf8）；asm/sem、pass、reference、spi（attr_slot）；asm/analyzer、asm/classpath、pass、reference（descriptor）；其余叶件仅测试
   * - log
     - CA_LOG 门面，接 libca_log
     - ``log_init.hpp``
     - CA_LOG 调用点

2. asm 域
---------

.. list-table::
   :header-rows: 1
   :widths: auto

   * - 模块
     - 职责
     - 关键头文件
     - 主要消费方
   * - asm/cfg
     - 基本块、CFG 后继/前驱/异常边、迭代支配树、可达集；底座映射 CodeEditor::blocks + resolveLabel + CodeUnit::exc
     - ``basic_block.hpp``、``control_flow_graph.hpp``、``cfg_analysis.hpp``
     - asm/analyzer、asm/sem、asm/stmt、ast
   * - asm/insn
     - opcode 分类谓词、栈效应表、指令工厂；底座映射 jbc::ir::Insn / CodeEditor 工厂
     - ``insn_op.hpp``、``insn_factory.hpp``
     - asm/analyzer、asm/sem、asm/stmt、pass
   * - asm/analyzer
     - 常量域、来源域、可空性事实域、跳转走向事实（branch_facts）、跨路径整数约束事实（path_conditions：分支谓词贴边、must 交集、死分支修剪，见 path_conditions 头注）、字符串/常量流事实（string_flow：来源、逃逸、Base64/XOR/char 偏移管线）+ 入参常量种子 + slot 级 def-use（有界到达定义集、异常边、字段访问事实，见 slot_def_use 头注）；别名分析（alias 域插件）与 reflection_interpreter（体级反射改写事实）驻本模块；底座映射 jbc::analysis::DomainEngine + IValueDomain，string_flow 设计见 string_flow 头注
     - ``def_use.hpp``、``null_domain.hpp``、``origin_domain.hpp``、``alias_analysis.hpp``、``reflection_interpreter.hpp``
     - def_use / null_domain / origin_domain：pass 与 asm/sem 的 slot_provenance；alias_analysis / reflection_interpreter：asm/remapper、reference、renamer。const_domain / branch_facts / path_conditions / string_flow 在本模块与测试之外零消费，pass 的常量折叠走 ast 模块（int_flow / constant_facts）
   * - asm/tmatcher
     - 匹配 DSL：combinator、capture、替换规则骨架；底座映射 CodeDom::order 窗口匹配
     - ``dsl.hpp``、``combinators.hpp``、``replace_rule.hpp``、``insn_planner.hpp``
     - pass（stack_operation：StackOperationSimplifier 经 ReplaceRule 组合子 + InsnPlanner 计划面）
   * - asm/classpath
     - 调用边提取（MemberKey 键）、可达、库类过滤、indy/MethodHandle 解析与 BSM 展开边、VarHandle 读写事实、惰性调用链枚举 + 调用树视图（简单路径/环叶/去重号/节点上限）；底座映射 promote + memberOf + keys + BootstrapMethodsAttr
     - ``call_graph.hpp``、``indy.hpp``
     - pass（indy_site_inliner）、reference
   * - asm/stmt
     - 保守结构化语句层：块级 if/while/for/do-while、语句↔指令窗口双映射、叶子整窗写回；底座映射 asm_cfg 快照 + CodeEditor insert/eraseBatch，见 statement_tree 头注
     - ``statement_tree.hpp``
     - 本模块与测试之外零消费
   * - asm/sem
     - 语义设施层。只读视图：FrameView（Strict 逐指令到达帧 + MethodSig 播种 + ITypeResolver 注入面 + UninitThis 探针）、SlotProvenanceView（栈/局部槽到达定义查询 + def→use 边（DUP 族按「复制槽不产定义、产使用边」补边）+ 切面槽干净判据）、RegionView（SESE 候选区域枚举：入口支配集 ∩ 出口锚后支配 + 单入口单出口过滤 + 异常同质/直线/jsr 旗标）、LivenessView（局部槽后向 may-liveness + 出口活跃集，异常 handler 边并入，写后杀/回边收敛）。outline（OutlinePlan，纯数据 + validate/apply 分离）：直线区域判据识别（planOutline 消费三视图）+ 落地（建合成 private static synthetic 方法 + invokestatic 调用点替换 + LNT/LVT 行拆分迁移 + 两侧 lower/SMT 再生/maxes 采用）+ copy-set 最小化（写回集 = 被写 ∩ 出口后活跃须空；def-use 恒等搬运剔除「先写后读/恒被重写」槽，槽重编号覆盖读写全集）+ DUP 规范化（tier-2：边界 DUP 原值升格 Stack 入参 + 调用点 DUP 复位插回原位；tier-3：dup_x1/SWAP 族跨切点结构性拒绝）+ goto 入边参数装载随入边走（标签锚定首条装载）+ LVT 越切点宽松开关（validate 默认拒绝，applier 显式裁剪档记 lvtDrops）。自足槽盖章：planOutline 按体首现序记自足槽 (nSlot, parentSlot)，apply 落 N 的 Code 嵌套 MjOutlineStamp 属性（RawAttr 承载 u16 计数 + 对序列；JVMS 4.7.1 未知嵌套属性 JVM 忽略面 + decodeAttr 兜底 RawAttr），planInline 识别侧嵌套属性白名单含盖章档、槽逆映射消费后自足槽原槽号 exact 对回，无章回落 fresh，半截/重复章 fail-closed。merge/inline 对偶（planInline 识别 outline$ 合成方法调用点 → MergePlan::apply 回迁体 + 调用点装载链剥离 + 复位 DUP 消解 + LNT/LVT 行逆搬运）：fail-closed 识别码 7 枚（NoInlineCandidate/NotOutlineSynthetic/CalleeNotStraightLine/CalleeTryCovered/CallSiteCountUnsupported/CallSiteShapeImpure/CalleeShapeImpure），往返语义等价按指令序列规范化对拍判定（非字节级；无章时自足槽 fresh 分配为已知不可恢复项）。插入原语（insert_prim）：insertAnchoredAtLabel 标签重锚批量插入（goto 入边首条装载锚定的承载原语）、insertBeforeInsn fallthrough 批量插入、copySetLoadPreamble copy-set 前导装载（描述符落局部/栈序列消费）、entryDupResetInsn DUP 复位发射（调用点侧栈形重排），值形态原语 descSlots/ValueFamily/loadOpOf/returnOpOf/explicitLocalOp/localOperandSlot/localOpSlotWidth/isControlTransfer。区域挑选策略（region_select）：RegionSelectRequest 候选集 + RegionView/FrameView/LivenessView 事实面全部指针可缺省（缺哪面跳过哪层预检）→ RegionDecision 挑选决策 + 优先序 + RegionSelectNote 全拒便签；默认保守策略 selectRegion 的事实面预检与 planOutline 判据同向：方法级 jsr / 候选级直线旗标 / 异常同质且 handler 集空 / 末条指令 goto（出口形态）/ UninitThis 存活 / 写回集为空（store/iinc 写槽 ∩ 出口锚后活跃）；规模次之排序（成员数升序最小切口、首成员块号破平，rankRegions 纯面供批量驱动复用）+ 冲突保守拒绝（等尺寸部分重叠对全拒；嵌套/重复不冲突）+ excludeOutlineRelay 档位排除「合成接力块」候选（apply 调用点块形态，判定事实与 planInline 的 NotOutlineSynthetic 同源）；插拔 = RegionSelectPolicy 纯数据档位 + RegionSelectFn 策略函数形状，新增策略只加在策略层不加核心。区域批量驱动（outline_driver）：driveOutlines 逐轮 selectRegion → planOutline → apply → 从 session 重取方法体重建 FrameView/RegionView/LivenessView → 再选（apply 之间必须重枚举，失效戳语义禁复用旧视图）；输入 session+MethodId+签名 + RegionSelectPolicy/RegionSelectFn 档位 + maxRounds 迭代上限 + 命名序号起点；输出 = 已 apply 轮次序列（每轮候选数/选中/成员数/策略便签/OutlineOutcome）+ 终止原因便签（候选耗尽/迭代上限/策略全拒/识别失败/落地失败/视图重建失败/父方法不可用）；单轮失败即停，已 apply 轮次不回滚（逐轮独立合法，同 OutlinePlan::apply 口径）。默认策略下存在「接力候选」：apply 后调用点块（装载+invokestatic+转发 goto）自身仍满足预检与出口形，可每轮再切一层，上限是唯一护栏
     - ``frame_view.hpp``、``slot_provenance.hpp``、``region_view.hpp``、``liveness_view.hpp``、``outline_plan.hpp``、``merge_plan.hpp``、``insert_prim.hpp``、``region_select.hpp``、``outline_driver.hpp``、``method_driver.hpp``
     - 仅 insert_prim 有外部消费：ast、pass（indy_site_inliner）；其余头文件只有本模块与测试消费

3. 资源与模型
-------------

.. list-table::
   :header-rows: 1
   :widths: auto

   * - 模块
     - 职责
     - 关键头文件
     - 主要消费方
   * - jar
     - jar_reader/jar_writer/manifest/jar_util + dos_time_util；manifest 保序字节级输出契约；错误走 ``Result<_, JarError>``
     - ``jar_reader.hpp``、``jar_writer.hpp``、``manifest.hpp``
     - model、asm/remapper
   * - model
     - resource_model/container/io/helper + container_stack（多容器合并视图，见 :ref:`container-cache-merge`\ ）；错误走 ModelError 枚举，路径统一 u8path
     - ``resource_model.hpp``、``resource_container.hpp``、``resource_io.hpp``、``container_stack.hpp``
     - analysis、asm/analyzer、asm/remapper、jasm、pass、reference、renamer、spi
   * - mapping
     - 格式注册表 + TinyV2 + shadow-alias + identifier\_*；格式输出字节级等价（怪异行为原样）；错误走 MappingError
     - ``mapping_format_registry.hpp``、``mapping_manager.hpp``、``tiny_v2_mapping.hpp``、``shadow_alias_format.hpp``
     - asm/remapper、pass、renamer
   * - hierarchy
     - 类/方法/字段层次内存图、ancestors/overrides；底座映射会话扫描 this/super/interfaces + keys
     - ``class_hierarchy.hpp``、``method_hierarchy.hpp``、``field_hierarchy.hpp``、``summary.hpp``
     - analysis、asm/analyzer、jasm、pass、reference、renamer、spi

4. 分析
-------

.. list-table::
   :header-rows: 1
   :widths: auto

   * - 模块
     - 职责
     - 关键头文件
     - 主要消费方
   * - ast
     - JVM 与 DEX 共用的方法体 AST（基本块 + 语句 + 终结符，符号身份经 KeyPool 解析，规格见 :ref:`semantic-ast`\ ）；控制流（块级可达与支配树、支配边界）；副作用摘要（局部堆效应与符号调用边）；常量折叠（块内常量事实 + 跨块整数常量事实）；jvm.hpp 为 classfile 适配器（读取现有 CodeUnit 并按需升格，提供整数/空值替换、不可达分支折叠、三元窗口折叠与常量改写批提交），dex.hpp 为 DEX 适配器（由 mjbase_dex 提供，见 :ref:`semantic-ast-dex`\ ）
     - ``method_body.hpp``、``control_flow.hpp``、``effects.hpp``、``constant_facts.hpp``、``int_flow.hpp``、``jvm.hpp``、``dex.hpp``
     - pass（constant_folder、constant_propagator、cons_jump_optimizer、local_constant_propagation、unreachable_insn_remover）、analysis（method_effect_analysis）、asm/cfg
   * - analysis
     - andersen（指针分析）/exception_flow/method_effect/class_scan/cycle_class_scan + cp_refs（引用事实）/lvt_display_policy（LVT 显示名策略）/semantic_fp（方法语义指纹引擎，规格见 :ref:`semantic-fp-spec`\ ）；反射身份契约；摘要键用 MemberKey（aliasMemberKey 建键）；method_frame 驱动器用 DomainEngine；别名分析驻 asm/analyzer
     - ``andersen_points_to.hpp``、``method_effect_analysis.hpp``、``exception_flow_analysis.hpp``、``class_scan.hpp``、``semantic_fp.hpp``、``cp_refs.hpp``
     - asm/analyzer、pass、project/analysis_db、reference、renamer
   * - reference
     - reference_index（.ridx 缓存读写）/reflection_binding_analyzer/global_reachability/resolved_call_graph（含 RTA 包装）/field_access_graph（调用边传播的字段读写摘要，见 field_access_graph 头注）；根来源 provider 化（entry_points/keep_rule/keep_roots：keep 规则/档位 + main 发现，共享谓词）；alias 经 aliasMemberKey 建键消费；.ridx 字节级保留；binding_analyzer fail-closed；类级引用扫描（NestHost/NestMembers/PermittedSubclasses/Record 组件描述符与嵌套 Signature/注解/ModuleMainClass+Module 的 mainClass·uses·provides）走 libjbc typed 解码面；provider 只读索引产值，无注册表/回调
     - ``reference_index.hpp``、``reflection_binding_analyzer.hpp``、``global_reachability.hpp``、``resolved_call_graph.hpp``、``field_access_graph.hpp``、``root_provider.hpp``
     - pass（devirtualize_single_target、unused_member_remover）

5. 变换与编排
-------------

.. list-table::
   :header-rows: 1
   :widths: auto

   * - 模块
     - 职责
     - 关键头文件
     - 主要消费方
   * - spi
     - pass 契约三级单元 + 编排 + sanitizer + resolver + common_super_class_provider；契约见 :ref:`pass-contract`\ ；帧链接：PassPipelineOptions::typeResolver 注入，Strict 重算 + maxes 采用 + SMT 再生，见 :ref:`pass-contract-pipeline`
     - ``pass.hpp``、``cf_pass.hpp``、``pass_pipeline.hpp``、``pass_registry.hpp``、``class_file_sanitize.hpp``、``frame_rewire.hpp``
     - pass、plugin、reference
   * - pass
     - 方法级/类级/容器级 pass 实现与默认注册表，按职责分族的规格见 :ref:`pass-catalog`\ ；LVT 重建由 LocalVariableAnnotator 承载，StackMapTable 再生归管线帧链（:ref:`pass-contract-pipeline`\ ），控制流变换的帧再算走同一接线点
     - ``default_pass_registry.cpp``、``builtin_pipelines.cpp``
     - 仓内无上游模块；经 spi 注册后由管线与仓外消费方使用
   * - plugin
     - pass-pack 装配接口：buildCommit 同源门 + ``<pack>.``\ 强制命名空间 + pack 配置闭包注册（``PackErrorKind``\ 失败码面 fail-closed）；内置 pass 经 default_pass_registry 组合根装配，pack 是外部扩充面。IPassPack / installPack 是仓外 pack 的装配契约，仓内无调用方
     - ``pack.hpp``
     - 仓外 pack；仓内仅测试
   * - jasm
     - JVM/资源两级服务；GAM 依赖按无缓存逐调用重建
     - ``jvm_jasm_service.hpp``、``resource_jasm_service.hpp``、``relaxed_verifier.hpp``
     - 测试面装配类字节（pass、jasm、analysis、reference、renamer）
   * - expr
     - 表达式树/解析/求值/化简/MBA 生成；对 hierarchy/model 零依赖
     - ``expr_node.hpp``、``expr_parser.hpp``、``expr_eval.hpp``、``expr_simplify.hpp``、``expr_mba_gen.hpp``
     - asm/analyzer（path_conditions）
   * - renamer
     - rename_engine/shadow_alias/shadow_token/name_suggestion_file/name_proposal/name_provider + rename_context/rename_plan/shadow_alias_store；shadow 建键走 aliasMemberKey。apply：引擎计划按登记序搬运成 MemberRemapPlan，经 applyResourceRemapPlan + RemapPolicy 就地应用，不另起手术代码；非空计划应用零变化返回 ApplyFailed（容器不动），空计划按 zero-applied 成功；默认 RemapPolicy{} 只改字节码面、类资源 URI 随类改名移动（类 URI 门 = bytecode 口径；resources 门只管 services/manifest/文本资源面）
     - ``rename_engine.hpp``、``rename_plan.hpp``、``shadow_alias.hpp``、``name_provider.hpp``
     - 仓内仅测试；消费方在仓外
   * - project
     - analysis_project（登记文件：模型、严格解析、写出各一个实现文件）+ project_store（bundle 存储引擎：布局、清单（解析、写出、事务各一个实现文件）、section 读写、恢复、单写者锁，实现按职责分在 project_store/ 目录）+ edit_ledger / edit_ledger_store（编辑台账行模型与存储，行校验、容器摘要、压实各一个实现文件）+ analysis_cache（xref/decompile 缓存 section 落盘），设计见 :ref:`schema-v2`\ 、:ref:`container-cache`\ ；契约值：schema/kind 串、sha256 形状、engine 自述串、锁语义
     - ``analysis_project.hpp``、``project_store.hpp``、``edit_ledger.hpp``、``analysis_cache.hpp``、``reachability_closure.hpp``
     - renamer；存储引擎由工程会话与仓外消费方持有
   * - project/analysis_db
     - 单文件 SQLite 工程库，一个事实层一个分面（``analysis_db/<层>.hpp``\ ）：身份与重命名覆盖层、条目身份、类/成员/引用事实、常量与资源串事实、producer 注册表、方法版本、可达闭包、出口遮蔽配置；查询面含引用反查与分页、层次闭包、文本搜索、普查投影、类相关性分析。分面表、名字口径与扩展方式见 :ref:`analysis-db`
     - ``analysis_db.hpp``、``analysis_db/``\ 各分面头文件
     - project（reachability_closure）；查询面的消费方在仓外
   * - project/entry_shape · class_kind · library_origin
     - entry_shape（条目路径形态 facet 全集 10 项）+ class_kind（类头形态投影派生，access + super 现算）+ library_origin（包前缀三档分类：Jdk/Known/Unknown，官方 10 + 第三方 16 根，kLibraryOriginRuleVersion 规则版本契约）
     - ``entry_shape.hpp``、``class_kind.hpp``、``library_origin.hpp``
     - census 投影取值面
   * - project/mask\_\*
     - mask_types + mask_regex_engine + mask_suspect + mask_evaluator（出口遮蔽判定族：规则数据面、suspect 四类旗标扫描、求值器判定序）；纯函数判定面无 IO
     - ``mask_types.hpp``、``mask_evaluator.hpp``、``mask_suspect.hpp``
     - 出口接线归仓外消费方
