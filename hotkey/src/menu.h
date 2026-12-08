/* Numeric Hotkeys: native character action menu, HSLR Steam build 25293526.
 * Include after host defines ga, PTR, VAL, FN, ready_class_slot, class_name, logmsg.
 * Unity main thread only. This file neither reads keys nor installs hooks.
 * Hook 0x947b50 -> hk_menu_show (original stored in orig_menu_show).
 * Call menu_tick AFTER original NewInputManager.Update (0x65C3A0).
 * held bits 0..6 represent top-row 1,2,3,4,5,6,0. Host filters modifiers.
 * blocked includes host text-entry/console/overlay gates and pending quick load.
 *
 * Local change vs. the audited original: the unused helper menu_context_equal()
 * is dropped, so the file compiles warning-free here. Nothing else was touched;
 * the untouched original is kept at reference/upstream/source/menu.h.
 */
typedef struct {
    void *stage, *actor, *menu;
    void *fsm_data; /* 【v2.10.7】OnClickXxx 写动作槽 [fsm_data+0x40]（-1 空闲/1 移动/5 道具/7 待机），派发探针要读它 */
    int action_epoch, stage_epoch;
    uint64_t generation;
} MenuContext;
/* 【v2.10.1】只读安全网：判断一段内存是否可读，再决定要不要解引用。
 * 托管对象被 GC 回收/被游戏销毁后，裸指针会变成野指针——先问 VirtualQuery，
 * 宁可这一帧不动作，也不拿野指针去调用游戏函数。 */
static bool wk_readable(const void *p, size_t bytes) {
    if (!p) return false;
    const BYTE *cur = (const BYTE *)p, *end = cur + bytes;
    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery(cur, &mbi, sizeof mbi) != sizeof mbi) return false;
        if (mbi.State != MEM_COMMIT) return false;
        if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
        cur = (const BYTE *)mbi.BaseAddress + mbi.RegionSize;
    }
    return true;
}

/* 【v2.10.1】按字段名解析托管对象布局。
 *
 * 起因（2026-10-28 实机闪退）：2.2.7 把 LogicMgr 的 CurState 属性改成字段
 * currentState，又把 UIManager.GetBaseViewByUIid 整个删掉；免版本跟进层的锚点
 * 搜索按字节上下文「就近」绑到了 AICommandMgr.get_CurBlockIdx /
 * ModBootChecker.Disable 之类的瘦函数，指纹再从新二进制重采样 → 校验全绿却
 * 指向错函数，门检查把 UI 对象当 ModBootChecker 调用，崩在
 * GameAssembly+0x2E7DD37。
 *
 * 教训：函数地址可以靠锚点兜底，**托管对象的字段偏移不能靠猜**。这里一律
 * 运行时向 il2cpp 要名字对应的偏移（游戏自己的布局，随构建自动正确）。
 * Java 类比：不写死反射字段的 slot，而是按字段名查找。 */
static int wk_field_offset(void *object, const char *name) {
    wk_bind_api(); /* 【v2.10.2】绑定由本函数自己保证，不依赖调用顺序 */
    if (!object || !ifn_class_get_fields || !ifn_field_get_name || !ifn_field_get_offset)
        return -1;
    void *klass = PTR(object, 0);
    if (!klass) return -1;
    void *iter = NULL, *field;
    while ((field = ifn_class_get_fields(klass, &iter)) != NULL) {
        const char *n = ifn_field_get_name(field);
        if (n && !strcmp(n, name)) return ifn_field_get_offset(field);
    }
    return -1;
}
/* 【v2.11.4】沿继承链查字段偏移。il2cpp_class_get_fields 只返回**本类声明**
 * 的字段，不含基类 —— 这就是 v2.11.3 里 ButtonClickedEvent 打出 fields(0)、
 * m_Calls@-1 的原因（m_Calls 声明在祖类 UnityEventBase 上）。Unity 的组件
 * 体系大量使用继承（Button → Selectable → UIBehaviour → MonoBehaviour →
 * Behaviour → Component → Object），任何「按名取字段」都必须走这条链。 */
static int wk_field_offset_ex(void *klass, const char *name, int *owner_depth) {
    wk_bind_api();
    if (owner_depth) *owner_depth = -1;
    if (!klass || !name || !ifn_class_get_fields || !ifn_field_get_name ||
        !ifn_field_get_offset) return -1;
    void *k = klass;
    for (int depth = 0; k && depth < 10; depth++) {
        void *iter = NULL, *field;
        while ((field = ifn_class_get_fields(k, &iter)) != NULL) {
            const char *n = ifn_field_get_name(field);
            if (n && !strcmp(n, name)) {
                if (owner_depth) *owner_depth = depth;
                return ifn_field_get_offset(field);
            }
        }
        k = ifn_class_get_parent ? ifn_class_get_parent(k) : NULL;
    }
    return -1;
}
/* 【v2.11.4】对象字段值转储：类本类声明的每个实例字段，打印「名@偏移=值」。
 * 用于看清 UIButtonEx / 列表项的真实布局（找 index/type 之类语义字段），
 * 以及确认 UnityEvent 的基类字段落在哪。只读、带可读性守卫。 */
static void menu_dump_obj_fields(void *obj, const char *tag) {
    if (!obj || !wk_readable(obj,0x10)) { logmsg("%s: object null/unreadable", tag); return; }
    void *k = PTR(obj,0);
    if (!k || !wk_readable(k,0x18)) { logmsg("%s: klass unreadable", tag); return; }
    if (!ifn_class_get_fields || !ifn_field_get_name || !ifn_field_get_offset) {
        logmsg("%s: field api unbound", tag); return;
    }
    char row[1000]; int n = 0, c = 0;
    void *iter = NULL, *f;
    while ((f = ifn_class_get_fields(k, &iter)) != NULL && c < 28) {
        ++c;
        const char *fn = ifn_field_get_name(f);
        int off = ifn_field_get_offset(f);
        if (off <= 0 || off > 0x400) continue;
        unsigned long long v = 0;
        if (wk_readable((char*)obj + off, 8)) v = *(unsigned long long*)((char*)obj + off);
        n += snprintf(row + n, sizeof(row) - n, "%s%s@%d=0x%llx",
                      n ? " " : "", fn ? fn : "?", off, v);
        if (n > (int)sizeof(row) - 130) break;
    }
    logmsg("%s(%d) %s", tag, c, c ? row : "(no instance field)");
}
/* 【v2.10.2】按方法名取原生入口 —— 比锚点/RVA 更硬的判据（方案 C 的最小实现）。
 *
 * 起因（2026-10-28 实机 v2.10.1 功能全失效）：门检查用 wk_field_offset 按名查
 * LogicMgr.currentState，但那批 il2cpp API 指针原先是懒绑在 class_by_name()
 * 里的，而 class_by_name 只在门检查第 4 步才被调用 —— 第一次按键时指针仍是
 * NULL，wk_field_offset 直接返回 -1，失败结果又被静态缓存，门从此永久关死
 * （日志只有一句 LogicMgr.currentState not found）。两个改动：① 绑定抽成
 * wk_bind_api()，谁用谁保证；② 解析失败不缓存，下帧重试。
 *
 * 这里再补一层：托管方法的地址直接问 il2cpp 要（MethodInfo 首字段就是原生
 * 入口指针），名字对不上才退回 RVA 常量。 */
static void *wk_method_ptr(void *klass, const char *name, int argc) {
    wk_bind_api();
    if (!klass || !ifn_method_from_name) return NULL;
    void *mi = ifn_method_from_name(klass, name, argc);
    if (!mi) return NULL;
    return *(void **)mi; /* MethodInfo.methodPointer */
}
/* 【2.2.0 排障】运行时字段转储：列出字段名/偏移/是否 static，静态字段再读出值。
 * 全部走 IL2CPP C API（GameAssembly 内部编译代码），不受 Il2CppClass 布局漂移影响。 */
static void wk_dump_fields(void *klass, const char *tag) {
    if (!klass || !ifn_class_get_fields || !ifn_field_get_name ||
        !ifn_field_get_type || !ifn_field_get_offset || !ifn_field_static_get_value)
        return;
    void *iter = NULL, *f;
    char row[1100];
    int n = 0, count = 0;
    while ((f = ifn_class_get_fields(klass, &iter)) != NULL && count < 40) {
        count++;
        const char *fn = ifn_field_get_name(f);
        void *ft = ifn_field_get_type(f);
        int off = ifn_field_get_offset(f);
        /* Il2CppType 内存布局：data@0（8B），attrs 位域在 +8 的低 16 位；0x10=STATIC */
        unsigned attrs = ft ? (*(unsigned int *)((char *)ft + 8)) : 0;
        int is_static = (attrs & 0x10) ? 1 : 0;
        n += snprintf(row + n, sizeof(row) - n, "%s%s@%d%s", n ? " | " : "",
                      fn ? fn : "?", off, is_static ? "[S]" : "");
        if (is_static) {
            unsigned long long v = 0;
            ifn_field_static_get_value(f, &v);
            n += snprintf(row + n, sizeof(row) - n, "=%llx", v);
        }
        if (n > (int)sizeof(row) - 200) break;
    }
    logmsg("%s fields(%d): %s", tag, count, count ? row : "(none)");
}
/* 【2.2.0 排障】类对象原始转储 0xB0..0xF8：定位 static_fields 指针搬去了哪 */
static void wk_dump_klass(void *klass, const char *tag) {
    if (!klass) return;
    char row[300];
    int n = 0;
    for (int i = 0xB0; i < 0x100; i += 8)
        n += snprintf(row + n, sizeof(row) - n, "+%x=%llx ", i,
                      (unsigned long long)(uintptr_t)PTR(klass, i));
    logmsg("%s klass 0xB0-0xF8: %s", tag, row);
}

static uint64_t menu_generation, menu_dispatched_generation;
static int menu_probe_frames; /* 【v2.10.7】>0 时每帧观察 FSM 动作槽，看派发写入何时被消费 */
static char last_b4_desc[64]; /* 【v2.10.8】actor 类名（首次解析后缓存，仅日志用） */
/* 【v2.10.8】空格待机的「挂起-补派发」状态（menu_reset 一并清理） */
static void *menu_pending_input;   /* 挂起中的待派发请求（input 对象） */
static int menu_pending_frames;
static int menu_b4_wait_logged;
static void *menu_last_shown; /* comparison only; never dereferenced */
/* 【v2.10.1】ShowAMenu 的 this 就是菜单实例。旧代码用
 * Game.UI.GetBaseViewByUIid(ui, 202) 去查它，而 2.2.7 已删除该 API（旧 RVA
 * 落到 ModBootChecker.Disable 上，这就是闪退的直接原因）。改为在钩子里捕获
 * 实例并挂 IL2CPP 强 GC 句柄持有——强句柄保证对象不被回收，取回时再做可读性
 * 校验，避免裸指针变野指针。
 * 【v2.10.3】句柄必须是 uintptr_t（本作句柄=chunk 指针+槽位，64 位；
 * 2.2.7 堆在 0x1E6x_xxxxxxxx，32 位会截断成野地址 → 必崩）。 */
static uintptr_t menu_handle;
static void *menu_live(void) {
    if (!menu_handle || !ifn_gchandle_target) return NULL;
    /* 护栏：句柄低 13 位是槽位（chunk 8 KB 对齐），所以 handle 所在 4 KB 页
     * 就是 chunk 头。页读不到说明句柄已失效/被截断 —— 直接丢弃，绝不解引用。 */
    if (!wk_readable((void *)(menu_handle & ~(uintptr_t)0xFFF), 0x40)) {
        static int handle_bad_logged;
        if (!handle_bad_logged) {
            handle_bad_logged = 1;
            logmsg("Menu handle 0x%llx looks invalid; dropped (menu not captured)",
                   (unsigned long long)menu_handle);
        }
        menu_handle = 0;
        return NULL;
    }
    void *object = ifn_gchandle_target(menu_handle);
    if (!object || !wk_readable(object, 0x20)) return NULL;
    return object;
}
static void (*orig_menu_show)(void *, void *);
static void hk_menu_show(void *self, void *method) {
    orig_menu_show(self, method);
    menu_last_shown = self;
    if (++menu_generation == 0) ++menu_generation;
    if (self && ifn_gchandle_new && ifn_gchandle_free) {
        if (menu_handle) { ifn_gchandle_free(menu_handle); menu_handle = 0; }
        menu_handle = ifn_gchandle_new(self, 0);
        /* 【v2.10.3】把手柄原值写进日志：本作句柄是 64 位地址，一旦被截断就会
         * 变成 0x00000000XXXXXXXX 这种畸形值，一眼可辨。 */
        if (config.verbose_log)
            logmsg("Menu handle 0x%llx (object %p)",
                   (unsigned long long)menu_handle, self);
    }
    /* 【v2.10.2】门检查还没跑就先留证据：菜单只要露过一次面，就把它的字段名 +
     * 真实偏移写进日志。v2.10.1 的转储写在门内部，门一关就永远看不到 —— 结果
     * 「按名解析失败」时手上一条现场数据都没有。 */
    static int show_dumped;
    if (!show_dumped && self && config.verbose_log && wk_readable(self, 0x100)) {
        show_dumped = 1;
        wk_dump_fields(PTR(self,0), "AMenu(show)");
        logmsg("AMenu(show) probe: +0x58=%d +0x68=%llx +0x90=%d",
               (int)VAL(bool,self,0x58),
               (unsigned long long)(uintptr_t)PTR(self,0x68),
               (int)VAL(bool,self,0x90));
    }
}
static void menu_reset(void) {
    /* The current presentation can become actionable when enabling this mod. */
    menu_dispatched_generation = 0;
    menu_probe_frames = 0;
    menu_pending_input = NULL; /* 【v2.10.8】mod 关闭时放弃挂起的待机派发 */
    menu_pending_frames = 0;
}
/* 【v2.10.8】菜单键列表一次性 dump —— 纯原始值版。
 * v2.10.7 教训：把 List 元素当对象指针解引用（class_name(PTR(it,0))）直接
 * 闪退（GA+0x15C00，Rcx=字符串数据 "Asse…"）—— menuBtnList 的元素类型/布局
 * 未经验证。本版只打印指针与首 8 字节的原始值，零解引用、零崩溃风险；
 * 布局解读放线下静态分析。HandleConfirm 备选方案启用前再按需恢复安全版。 */
static void menu_btnlist_probe(void *menu) {
    static bool dumped;
    if (dumped || !menu || !wk_readable(menu,0x70)) return;
    dumped = true;
    int off = wk_field_offset(menu, "menuBtnList");
    if (off <= 0) off = 0x68; /* 运行时解析失败才用 33 字段布局实测值 */
    void *list = PTR(menu,(unsigned)off);
    if (!list || !wk_readable(list,0x20)) {
        logmsg("BtnList probe: list unavailable (off=+0x%X)", off);
        return;
    }
    int count = VAL(int,list,0x18);
    void **items = (void**)PTR(list,0x10);
    if (count <= 0 || count > 32 || !wk_readable(items,(size_t)count*sizeof(void*))) {
        logmsg("BtnList probe: bad count=%d", count);
        return;
    }
    logmsg("BtnList probe: count=%d off=+0x%X (raw, no deref)", count, off);
    for (int i=0;i<count && i<12;i++) {
        unsigned long long v = (unsigned long long)(uintptr_t)items[i];
        logmsg("BtnList[%d] raw=0x%llx", i, v);
    }
}
static bool menu_class_is(void *object, const char *wanted) {
    if (!object) return false;
    const char *name = class_name(PTR(object,0));
    return name && !strcmp(name,wanted);
}
static void *menu_game_fields(void) {
    void *klass=class_by_name("", "Game");
    if (!klass) return NULL;
    void *fields=PTR(klass,0xB8);
    /* 同 LogicMgr：按名解析不触发 ClassInit，静态区未分配时强制初始化一次 */
    if (!fields && class_init) {
        static int init_tried;
        if (!init_tried) {
            init_tried = 1;
            class_init(klass);
            fields = PTR(klass, 0xB8);
            logmsg("Game class-init forced, static area now %s",
                   fields ? "available" : "STILL NULL");
            wk_dump_fields(klass, "Game");
            wk_dump_klass(klass, "Game");
        }
    }
    return fields;
}
/* 【v2.10.8 引入 / v2.10.9 简化】派发后的逐帧观察点：由 waitkey.c 的每帧
 * 钩子调用，跟踪 FSM 动作槽与 CharEntity+0xB4（值变化才打日志）。
 * v2.10.8 的「挂起-补派发」已随 OnClickCustom 路线一起废弃（实测定案该值
 * 恒 0、真实点击不走 OnClickCustom），只保留观察。 */
static void menu_probe_tick(void) {
    if (menu_probe_frames <= 0) return;
    --menu_probe_frames;
    void *fields = menu_game_fields();
    void *fsm_data = fields ? PTR(fields,0x90) : NULL;
    void *stage = fields ? PTR(fields,0xF0) : NULL;
    if (!fsm_data || !wk_readable(fsm_data,0x44)) return;
    void *actor_p = (stage && wk_readable(stage,0x118))
                  ? FN(0x8086D0,void*,void*,void*)(stage,NULL) : NULL;
    int b4 = (actor_p && wk_readable(actor_p,0xB8)) ? VAL(int,actor_p,0xB4) : -1;
    int slot = VAL(int,fsm_data,0x40);
    int epoch = (stage && wk_readable(stage,0xB8)) ? VAL(int,stage,0xA8) : -1;
    static int last_slot = -99, last_epoch = -99, last_b4 = -99;
    if (slot != last_slot || epoch != last_epoch || b4 != last_b4 ||
        menu_probe_frames == 0) {
        /* 首次拿到 actor 时补一句类名，确定 +0xB4 属于什么对象 */
        if (actor_p && !last_b4_desc[0]) {
            void *k = PTR(actor_p,0);
            if (k && wk_readable(k,8)) {
                const char *c = class_name(k);
                if (c && wk_readable(c, 1))
                    snprintf(last_b4_desc, sizeof last_b4_desc, "%s", c);
            }
        }
        last_slot = slot; last_epoch = epoch; last_b4 = b4;
        logmsg("Probe frame(+%d left): fsm slot=%d stage epoch=%d actor+0xB4=%d (actor cls=%s)",
               menu_probe_frames, slot, epoch, b4, last_b4_desc);
    }
}
/* 【2.2.0 适配】LogicMgr 的静态单例已被游戏移除（6 字段全实例、无任何 static，
 * 静态区不再分配）。改为挂钩 LogicMgr$$Update（0x671C70，每帧被 Unity 调用、
 * this 即实例）捕获实例。Hook 装不上时门绕过 LogicMgr 检查（非致命），
 * 由下游 FSM 门兜底。 */
static int wk_logicmgr_hook_ok;
static void *(*orig_logicmgr_update)(void *, void *);
static void *wk_logicmgr_self;
static void hk_logicmgr_update(void *self, void *method) {
    wk_logicmgr_self = self;
    orig_logicmgr_update(self, method);
}
static bool menu_logic_ready(void) {
    if (!wk_logicmgr_hook_ok) return true; /* 退化路径：仅靠 IsBlocking + FSM 门 */
    if (!wk_logicmgr_self) {
        static int logged;
        if (!logged) {
            logged = 1;
            logmsg("LogicMgr instance not captured yet (waiting for Update)");
        }
        return false;
    }
    /* 【v2.10.2】LogicState: 0=None 1=MainMenu 2=Scenario 3=BigMap 4=Loading …
     * 三级取值，越靠前越权威，全部失败才不放行：
     *   ① 按方法名取 LogicMgr$$get_CurState 的原生入口 —— 元数据确认 2.2.7
     *      仍然存在这个方法（12 个方法里有 get_CurState），名字比 RVA 可靠；
     *   ② 按字段名读 currentState（2.2.7 的 6 个字段之一是它就够了）；
     *   ③ 都不行 → fail-closed，并把类字段表打进日志（下次不用再逆向）。
     * ★ 解析失败**不缓存**：v2.10.1 把 -1 缓存进 static，又碰上 il2cpp API
     * 尚未绑定，结果门永久关死（本次「空格失效」的直接原因）。 */
    void *klass = PTR(wk_logicmgr_self, 0);
    static void *fn_cur_state;      /* ①  get_CurState 原生入口 */
    static void *fn_cur_logic;      /*     get_CurLogic 原生入口 */
    static int state_off = -2;      /* ②  currentState 字段偏移 */
    static int logged_fail;
    if (!fn_cur_state && state_off < 0) {
        fn_cur_state = wk_method_ptr(klass, "get_CurState", 0);
        if (!fn_cur_state) state_off = wk_field_offset(wk_logicmgr_self, "currentState");
        if (fn_cur_state)
            logmsg("LogicMgr.state via %s", "get_CurState() by name");
        else if (state_off >= 0)
            logmsg("LogicMgr.state via field currentState -> +0x%X", state_off);
        else if (!logged_fail) {
            logged_fail = 1;
            logmsg("LogicMgr.state unresolved (fn=%d field=%d api=%d/%d); gated off",
                   fn_cur_state ? 1 : 0, state_off, ifn_class_get_fields ? 1 : 0,
                   ifn_method_from_name ? 1 : 0);
            wk_dump_fields(klass, "LogicMgr");
        }
    }
    if (!fn_cur_state && state_off < 0) return false;
    int st = fn_cur_state ? ((int (*)(void *, void *))fn_cur_state)(wk_logicmgr_self, NULL)
                          : (int)VAL(int,wk_logicmgr_self,state_off);
    int changing = (int)FN(0x6721B0,bool,void*,void*)(wk_logicmgr_self,NULL);
    if (st != 2 || changing) {
        static char last_sig[96];
        char sig[96];
        snprintf(sig, sizeof(sig), "state=%d changing=%d", st, changing);
        if (strcmp(sig, last_sig)) {
            snprintf(last_sig, sizeof(last_sig), "%s", sig);
            logmsg("menu_logic_ready stage-A: %s", sig);
        }
        return false;
    }
    if (!fn_cur_logic) fn_cur_logic = wk_method_ptr(klass, "get_CurLogic", 0);
    void *logic = fn_cur_logic
                ? ((void *(*)(void *, void *))fn_cur_logic)(wk_logicmgr_self, NULL)
                : FN(0x672130,void*,void*,void*)(wk_logicmgr_self,NULL);
    /* 【v2.10.1】旧代码还检查 logic+0x10/+0x20 两个标志位；2.2.7 的 Logic 布局
     * 漂移后这两个偏移不可信，改为类名判定（战斗中当前 logic 就是
     * ScenarioLogic，与 speedkey 的 range gate 同款判据）。 */
    if (!logic || !wk_readable(logic, 0x28) || !menu_class_is(logic,"ScenarioLogic")) {
        static char last_sig[96];
        char sig[96];
        const char *cls = logic ? class_name(PTR(logic,0)) : NULL;
        snprintf(sig, sizeof(sig), "logic=%p class=%s", logic, cls ? cls : "(null)");
        if (strcmp(sig, last_sig)) {
            snprintf(last_sig, sizeof(last_sig), "%s", sig);
            logmsg("menu_logic_ready stage-B: %s", sig);
        }
        return false;
    }
    return true;
}
static bool menu_top_submit(void *input,void *menu) {
    /* Native TriggerEvent continues after a handler returns false. The
       always-registered gamepad cursor precedes all UI, including AMenu.
       Recognize only that exact handler and its side-effect-free false gates;
       never invoke a handler merely to discover whether it would consume. */
    void *delegates=PTR(input,0x60);
    /* 【v2.10.1】NewInputManager 的布局也可能漂移：先把指针过一遍只读安全网，
     * 拿野指针去调 GetSubscribersOrderedByLayer 同样会闪退。 */
    if (!delegates || !wk_readable(delegates, 0x20)) return false;
    void *list=FN(0x658BE0,void*,void*,void*,void*)(input,delegates,NULL);
    if (!list || !wk_readable(list, 0x20)) return false;
    if (VAL(int,list,0x18)<=0 || VAL(int,list,0x18)>128) return false;
    void *items=PTR(list,0x10);
    if (!items || !wk_readable(items, 0x20)) return false;
    for (int i=0;i<VAL(int,list,0x18);i++) {
        void *handler=PTR(items,0x20+16*i); /* SubscriberInfoSimple stride 16 */
        void *target=handler?PTR(handler,0x20):NULL;
        if (target==menu) return true;
        if (menu_class_is(target,"UIMouseCursor") &&
            PTR(handler,0x10)==(BYTE*)ga+rva_of(0xACC250) &&
            !(VAL(bool,input,0x144) && VAL(bool,target,0x60) && VAL(int,target,0x64)>0)) continue;
        return false; /* unknown higher handler: fail closed */
    }
    return false;
}
/* Remote-diagnosis aid: menu_safe_context records WHERE it gave up, and
 * menu_tick logs it (verbose_log only, throttled to step changes) so a user's
 * log can answer "I pressed the key and nothing happened". */
static int menu_gate_step, menu_gate_logged;
/* 【v2.10.4】初值必须是 -1：门通过时 menu_gate_step==0，初值若为 0 则"按钮不可用"
 * 这条日志永远不触发（v2.10.3 现场就是这样，按了没反应却零日志）。 */
static int menu_btn_logged = -1;
static const char *const menu_gate_names[] = {
    "passed",
    "input frame already consumed",
    "game logic not ready (loading/paused?)",
    "timeScale too small",
    "game fields unavailable",
    "stage/fsm data unavailable",
    "fsm transition in progress",
    "stage is not an actionable AMenu stage",
    "active FSM state is not FsmState_AMenu",
    "fsm sub-state busy",
    "current actor unavailable",
    "action menu panel not open/usable",
    "menu is not the top input subscriber",
};
static bool menu_safe_context(void *input,MenuContext *out) {
    if (out) memset(out,0,sizeof(*out));
    menu_gate_step=1;
    if (!input || PTR(input,0x28) || VAL(bool,input,0x17D)) return false;
    menu_gate_step=2;
    bool blocking = FN(0x6D8830,bool,void*)(NULL);
    if (blocking) {
        /* 【2.2.0 排障】IsBlocking 恒真的可能性单独打点 */
        static bool logged_blocking;
        if (!logged_blocking) {
            logged_blocking = true;
            logmsg("menu gate: ModUIInputBlocker.get_IsBlocking=true (blocking the gate)");
        }
        return false;
    }
    if (!menu_logic_ready()) return false;
    menu_gate_step=3;
    if (FN(0x4002A40,float,void*)(NULL)<=0.0001f) return false;
    menu_gate_step=4;
    void *fields=menu_game_fields();
    if (!fields) return false;
    menu_gate_step=5;
    void *stage=PTR(fields,0xF0), *fsm_data=PTR(fields,0x90), *fsm_mgr=PTR(fields,0x30);
    /* StageManager.fsmData is an unused legacy field, normally NULL even
       while the native menu is actionable. Native menu handlers use Game's
       current FsmStageData; validate that active FSM below. */
    if (!stage || !fsm_data || !fsm_mgr) return false;
    menu_gate_step=6;
    if (FN(0x7ABE10,bool,void*,void*)(fsm_mgr,NULL)) return false;
    menu_gate_step=7;
    if (VAL(int,stage,0x40)!=12 || !VAL(bool,stage,0x1C0) ||
        VAL(bool,stage,0x23D) || VAL(bool,stage,0x23E) || VAL(bool,stage,0x2A1) ||
        VAL(int,stage,0xD4)!=0 || VAL(int,fsm_data,0x40)!=-1) return false;
    menu_gate_step=8;
    void *fsm=PTR(fsm_data,0x10), *state=fsm?PTR(fsm,0x20):NULL;
    if (!fsm || VAL(bool,fsm,0x28) || !menu_class_is(state,"FsmState_AMenu")) return false;
    menu_gate_step=9;
    if (FN(0x9C8690,bool,void*,void*)(fsm_data,NULL)) return false;
    menu_gate_step=10;
    void *actor=FN(0x8086D0,void*,void*,void*)(stage,NULL);
    if (!actor) return false;
    menu_gate_step=11;
    /* 【v2.10.1】旧代码 ui=Game.UI，再 FN(0x68E800)(ui,202) 取 NewUIScenarioAMenu。
     * 2.2.7 删除了 GetBaseViewByUIid，该 RVA 现指向 ModBootChecker.Disable ——
     * 把 UI 对象当成它的 this，会写坏对象并在拼字符串时崩（本次闪退的直接原因）。
     * 现在直接用 ShowAMenu 钩子捕获的实例（强 GC 句柄持有 + 可读性校验）。 */
    void *menu=menu_live();
    if (!menu_class_is(menu,"NewUIScenarioAMenu")) return false;
    /* 【v2.10.2】0x90 原本是硬编码，33 字段布局下不可信；isHiding 按名取，
     * 名字找不到才退回旧偏移。0x58 落在基类区间（自有字段从 0xA0 起），保留。 */
    static int hiding_off=-2;
    if (hiding_off==-2) {
        int off=wk_field_offset(menu,"isHiding");
        hiding_off = off>=0 ? off : 0x90;
        if (config.verbose_log)
            logmsg("Menu.isHiding -> +0x%X (%s)", hiding_off,
                   off>=0?"field isHiding":"fallback 0x90");
    }
    if (VAL(bool,menu,0x58) || VAL(bool,menu,hiding_off) ||
        !FN(0x3FED630,bool,void*,void*)(menu,NULL)) return false;
    menu_gate_step=12;
    /* 【v2.10.1】go_Go_menu_main 按字段名取；**拿不到就不派发**——33 字段布局
     * 下的旧偏移 0xA8 很可能指向别的字段，按错对象点按钮比功能失效更危险。
     * 【v2.10.2】解析失败不再缓存进 static，下帧重试。 */
    static int main_off=-2;
    if (main_off<0) {
        int off=wk_field_offset(menu,"go_Go_menu_main");
        if (off>0) {
            main_off=off;
            if (config.verbose_log)
                logmsg("Menu.main -> +0x%X (field go_Go_menu_main)", off);
        }
    }
    if (main_off<0) {
        static int logged;
        if (!logged) { logged=1; logmsg("Menu.main unresolved: field go_Go_menu_main not found"); }
        return false;
    }
    void *main=PTR(menu,main_off);
    if (!main || !wk_readable(main,0x20) ||
        !FN(0x3FF53E0,bool,void*,void*)(main,NULL) || !menu_top_submit(input,menu)) return false;
    menu_gate_step=0;
    /* Handles activation of the mod while the current menu was already shown.
       All ordinary menu reopenings are counted by hk_menu_show. */
    if (menu_last_shown!=menu || !menu_generation) {
        menu_last_shown=menu;
        if (++menu_generation==0) ++menu_generation;
    }
    if (out) {
        out->stage=stage; out->actor=actor; out->menu=menu;
        out->fsm_data=fsm_data;
        out->action_epoch=VAL(int,stage,0xA8); out->stage_epoch=VAL(int,stage,0xAC);
        out->generation=menu_generation;
    }
    return true;
}
/* 【流程 7】按钮资格检查：按字段名从菜单对象里取目标按钮
 * （顺序 = 移动/攻击/特殊技/魔法/道具/状态/待机），要求按钮激活、冷却已到
 * （now-lastClick >= cooldown）、且真实挂在菜单的可点列表里。
 *
 * 【v2.10.1】2.2.7 起 NewUIScenarioAMenu 从 8 个按钮字段扩到 33 个字段，
 * 旧的 0xB0/0xB8/0xC8/0xC0/0xE0/0xD8/0xE8 随时可能整体错位（错位=点错对象，
 * 一样会闪退）。改为按字段名解析，字段名与构建无关：
 *   Move / NrlAtk / SpecSkill / MagicSkill / Item / Status / Cover(待机)
 * 【v2.10.2】名字找不到就**不派发**（旧偏移在 33 字段布局下指向未知对象，
 * 按错按钮会真的改游戏状态，比「按了没反应」糟糕得多）。
 * Java 类比：调用 Service 前的参数+状态预检，任一不满足就返回 null。 */
static const char *const menu_btn_field[7] = {
    "btn_Button_Move", "btn_Button_NrlAtk", "btn_Button_SpecSkill",
    "btn_Button_MagicSkill", "btn_Button_Item", "btn_Button_Status",
    "btn_Button_Cover"
};
static int menu_btn_off[7] = {-2,-2,-2,-2,-2,-2,-2};
/* 【v2.10.5】可派发类判据：2.2.7 的按钮类是 Unity 标准 Button（实机日志
 * class=Button），旧版是 UIButtonEx。两代类都要放行。 */
static bool menu_btn_cls_ok(const char *cls) {
    return cls && (!strcmp(cls,"UIButtonEx") || !strcmp(cls,"Button"));
}
/* 【v2.10.4】资格判定诊断：每一步失败都带真实值落日志（每种原因只打一次）。
 *
 * 上一版失败日志的条件是 `menu_gate_step != menu_btn_logged`，而门通过时
 * menu_gate_step 正好是 0，menu_btn_logged 初值也是 0 —— 失败时一个字都不打，
 * 现场只剩「按了没反应」。诊断必须能被触发，否则等于没有。 */
static int btn_diag_mask;
#define BTN_DIAG(bit, ...) do {                                             \
    if (config.verbose_log && !(btn_diag_mask & (1 << (bit)))) {             \
        btn_diag_mask |= 1 << (bit);                                        \
        char _bd[320];                                                      \
        snprintf(_bd, sizeof _bd, __VA_ARGS__);                              \
        logmsg("Button diag[%d]: %s", (bit), _bd);                           \
    }                                                                       \
} while (0)
static void *menu_eligible_button(void *menu,unsigned index) {
    if (index>=7) return NULL;
    unsigned shown = index==6 ? 0 : index+1;
    if (menu_btn_off[index]<0) {
        int off=wk_field_offset(menu,menu_btn_field[index]);
        if (off>0) {
            menu_btn_off[index]=off;
            if (config.verbose_log) {
                void *probe=PTR(menu,(unsigned)off);
                const char *cls=(class_name && probe && wk_readable(probe,8)) ? class_name(PTR(probe,0)) : NULL;
                logmsg("Button %u -> +0x%X (%s) class=%s object=0x%llx", shown, off,
                       menu_btn_field[index], cls?cls:"?",
                       (unsigned long long)(uintptr_t)probe);
            }
        } else {
            BTN_DIAG(5,"Button %u: field %s not found in class layout",
                     shown, menu_btn_field[index]);
            return NULL;
        }
    }
    void *button=PTR(menu,(unsigned)menu_btn_off[index]);
    if (!button || !wk_readable(button,0x80)) {
        BTN_DIAG(1,"Button %u: object 0x%llx missing or not readable", shown,
                 (unsigned long long)(uintptr_t)button);
        return NULL;
    }
    const char *bcls = (class_name && wk_readable(button,8)) ? class_name(PTR(button,0)) : NULL;
    /* 【v2.10.5】isActiveAndEnabled 不再拦截：实机日志证明 2.2.7 的按钮类是
     * Unity 标准 Button，且组件 enabled=false（菜单可能自己驱动选中状态），
     * 拦截只会让功能全灭。真正的可点性交给 IsInteractable + activeInHierarchy。 */
    if (!FN(0x3FED630,bool,void*,void*)(button,NULL)) {
        BTN_DIAG(2,"Button %u (%s) isActiveAndEnabled=false (logged only; not gating)",
                 shown, bcls?bcls:"?");
    }
    if (!FN(0x43783B0,bool,void*,void*)(button,NULL)) {
        BTN_DIAG(3,"Button %u (%s) IsInteractable=false", shown, bcls?bcls:"?");
        return NULL;
    }
    void *go=FN(0x3FEE8C0,void*,void*,void*)(button,NULL);
    if (!go || !FN(0x3FF53E0,bool,void*,void*)(go,NULL)) {
        BTN_DIAG(4,"Button %u (%s) gameObject 0x%llx inactive", shown, bcls?bcls:"?",
                 (unsigned long long)(uintptr_t)go);
        return NULL;
    }
    /* 【v2.10.2】menuBtnList 也按名取：33 字段布局下 0x68 已不是它。
     * 【v2.10.4】解析不到不再直接放弃——按钮本身在 UI 层面已被判定可用，
     * 见下面的降级分支。 */
    static int btnlist_off=-2;
    if (btnlist_off<0) {
        int off=wk_field_offset(menu,"menuBtnList");
        if (off>0) btnlist_off=off;
        else {
            BTN_DIAG(6,"Menu.menuBtnList unresolved; UI-state fallback only");
            return menu_btn_cls_ok(bcls) ? button : NULL;
        }
    }
    void *list=PTR(menu,btnlist_off);
    void *items=(list && wk_readable(list,0x20)) ? PTR(list,0x10) : NULL;
    int count=list?VAL(int,list,0x18):-1;
    if (!items || count<0 || count>16) {
        BTN_DIAG(7,"menuBtnList 0x%llx items 0x%llx count=%d unusable",
                 (unsigned long long)(uintptr_t)list,
                 (unsigned long long)(uintptr_t)items, count);
        return menu_btn_cls_ok(bcls) ? button : NULL;
    }
    /* 一次性把列表前几项的指针槽打进日志：以后布局再变，从日志就能反推。 */
    static int layout_dumped;
    if (!layout_dumped && config.verbose_log && count>0) {
        layout_dumped=1;
        char row[700]; int n=0, lim=count<8?count:8;
        for (int k=0;k<lim;k++) {
            void *e=PTR(items,0x20+8*k);
            void *x=(e && wk_readable(e,0x20)) ? PTR(e,0x18) : NULL;
            n += snprintf(row+n, sizeof(row)-n, " [%d]e=0x%llx e+10=0x%llx x=0x%llx x+68=0x%llx",
                          k, (unsigned long long)(uintptr_t)e,
                          (unsigned long long)(uintptr_t)(e?PTR(e,0x10):NULL),
                          (unsigned long long)(uintptr_t)x,
                          (unsigned long long)(uintptr_t)(x?PTR(x,0x68):NULL));
            if (n > (int)sizeof(row)-140) break;
        }
        logmsg("menuBtnList layout: count=%d items=0x%llx%s", count,
               (unsigned long long)(uintptr_t)items, row);
        /* 把第 0 项的字段表按名 dump 出来：列表项布局若已变，日志里直接能读到
         * 真实字段名与偏移，不必再靠猜 entry+0x18 / ex+0x68 这类硬编码。 */
        if (count>0) {
            void *e0=PTR(items,0x20);
            void *x0=(e0 && wk_readable(e0,0x20)) ? PTR(e0,0x18) : NULL;
            if (e0 && wk_readable(e0,8)) wk_dump_fields(PTR(e0,0), "menuBtnList[0]");
            if (x0 && wk_readable(x0,8)) wk_dump_fields(PTR(x0,0), "menuBtnList[0].ex");
        }
        if (button && wk_readable(button,8)) wk_dump_fields(PTR(button,0), "btn_Button_Cover");
    }
    for (int n=0;n<count;n++) {
        void *entry=PTR(items,0x20+8*n), *ex=entry?PTR(entry,0x18):NULL;
        if (!ex || PTR(ex,0x68)!=button || PTR(entry,0x10)!=go) continue;
        if (!FN(0x3FED630,bool,void*,void*)(ex,NULL)) {
            BTN_DIAG(8,"Button %u: list entry 0x%llx matches but ex 0x%llx inactive",
                     shown, (unsigned long long)(uintptr_t)entry,
                     (unsigned long long)(uintptr_t)ex);
            return NULL;
        }
        float now=FN(0x4002B00,float,void*)(NULL);
        float last=VAL(float,ex,0x70), cool=VAL(float,ex,0x20);
        if (!(now-last>=cool)) {
            BTN_DIAG(9,"Button %u: cooldown now=%.3f last=%.3f cd=%.3f", shown, now, last, cool);
            return NULL;
        }
        return ex;
    }
    /* 【v2.10.4】列表匹配不上（2.2.7 的菜单项布局可能已变）时的安全降级：
     * 按钮对象已通过「激活 + 可交互 + 可见」三项 UI 检查，且类名就是
     * UIButtonEx（InvokeClick 的宿主）——直接派发按钮本身，走游戏自己的点击
     * 入口。这仍然比「按了没反应」安全：UI 层面不可点的情况上面已经拦掉，
     * 重复点击由 menu_dispatched_generation 兜住。 */
    BTN_DIAG(10,"Button %u: menuBtnList match failed (count=%d button=0x%llx go=0x%llx cls=%s); %s",
             shown, count, (unsigned long long)(uintptr_t)button,
             (unsigned long long)(uintptr_t)go, bcls?bcls:"?",
             menu_btn_cls_ok(bcls) ? "dispatching button directly" : "dispatch disabled");
    return menu_btn_cls_ok(bcls) ? button : NULL;
}
/* 【v2.10.5】派发按名化。实机证据（v2.10.4 日志）：
 *   Button 0 -> +0xD0 (btn_Button_Cover) class=Button ...
 * 2.2.7 把按钮从 UIButtonEx 换成了 Unity 标准 Button，旧 InvokeClick RVA 只对
 * UIButtonEx 有效。新主路径 = 读 m_OnClick 字段（Button 自己声明的 UnityEvent），
 * 沿继承链按名找 Invoke()（ButtonClickedEvent : UnityEvent : UnityEventBase，
 * Invoke 声明在基类）调用 —— 与鼠标点击最终执行的是同一份回调；
 * 类是 UIButtonEx 时仍走旧 InvokeClick。两条都不可用 = fail-closed。 */
static bool menu_invoke_button(void *btn) {
    if (!btn || !wk_readable(btn,8)) return false;
    const char *cls=class_name(PTR(btn,0));
    if (cls && !strcmp(cls,"UIButtonEx")) {
        FN(0xA95D90,void,void*,void*)(btn,NULL);
        return true;
    }
    wk_bind_api();
    int off=wk_field_offset(btn,"m_OnClick");
    if (off>0) {
        void *ev=PTR(btn,(unsigned)off);
        if (ev && wk_readable(ev,0x20)) {
            void *k=PTR(ev,0);
            for (int i=0;k && wk_readable(k,8) && i<4;i++) {
                void *fn=wk_method_ptr(k,"Invoke",0);
                if (fn) { ((void(*)(void*,void*))fn)(ev,NULL); return true; }
                k = ifn_class_get_parent ? ifn_class_get_parent(k) : NULL;
            }
        }
    }
    if (config.verbose_log)
        logmsg("Dispatch failed: class=%s m_OnClick_off=%d (no Invoke() found)",
               cls?cls:"?", off);
    return false;
}
/* 【v2.11.0】全守卫的类名读取：obj → klass(+0x00) → name(+0x10) → 逐字节拷贝。
 * v2.10.7 的闪退就是把垃圾指针喂给 il2cpp API（class_name 内部解引用）。
 * 本版每一步解引用前都做 wk_readable 检查，任何一步不可读就放弃 —— 纯读，
 * 零 API 调用，垃圾输入只会得到 NULL。8 个槽位轮转避免日志互相覆盖。 */
static const char *menu_safe_type_name(void *obj) {
    static char buf[8][48];
    static int slot = -1;
    if (!obj || !wk_readable(obj,0x10)) return NULL;
    void *k = PTR(obj,0);
    if (!k || !wk_readable(k,0x18)) return NULL;
    const char *n = PTR(k,0x10); /* Il2CppClass: image/gc_desc/name */
    if (!n || !wk_readable(n,1)) return NULL;
    slot = (slot+1) & 7;
    char *b = buf[slot];
    int i = 0;
    for (; i<47 && wk_readable(n+i,1) && n[i]; ++i) b[i] = n[i];
    b[i] = 0;
    return b[0] ? b : NULL;
}
/* 【v2.11.1】沿继承链按名找方法：get_gameObject 声明在 Component 基类、
 * get_name 在 UnityEngine.Object，il2cpp_class_get_method_from_name 只查
 * 类自身，必须用 il2cpp_class_get_parent（v2.10.5 已绑定）向上走。 */
static void *menu_method_walk(void *klass, const char *name, int argc) {
    if (!ifn_class_get_parent) return NULL;
    for (void *k = klass; k && wk_readable(k,8); k = ifn_class_get_parent(k)) {
        void *fn = wk_method_ptr(k, name, argc);
        if (fn) return fn;
    }
    return NULL;
}
/* 【v2.11.1】读组件的 GameObject 名字。v2.11.0 定案：menuBtnList 项是
 * NewUIAMenuButton 包装、内层 UIButtonEx，而 btn_Button_Cover 是 Unity
 * Button —— 两套对象体系，指针匹配不可能成立；但它们挂在同一个
 * GameObject 上，GO 名字（如 "btn_Button_Cover"）是唯一稳定锚点。
 * 安全边界：先 menu_safe_type_name 确认是合法组件，再调游戏自身的
 * icall（get_gameObject/get_name，游戏每帧都在调）；字符串逐字符守卫读。 */
static bool menu_comp_go_name(void *comp, char *out, size_t cap) {
    out[0] = 0;
    if (!comp || !ifn_class_get_parent || !wk_readable(comp,0x10)) return false;
    if (!menu_safe_type_name(comp)) return false; /* 类名都读不出 = 不是合法组件 */
    void *k = PTR(comp,0);
    void *fn_go = menu_method_walk(k, "get_gameObject", 0);
    if (!fn_go) return false;
    void *go = ((void*(*)(void*,void*))fn_go)(comp, NULL);
    if (!go || !wk_readable(go,0x10)) return false;
    void *gk = PTR(go,0);
    if (!gk || !wk_readable(gk,8)) return false;
    void *fn_nm = menu_method_walk(gk, "get_name", 0);
    if (!fn_nm) return false;
    void *str = ((void*(*)(void*,void*))fn_nm)(go, NULL);
    if (!str || !wk_readable(str,0x14)) return false;
    int len = VAL(int,str,0x10);
    if (len <= 0 || len > 128) return false;
    size_t n = 0;
    for (int i=0;i<len && n+1<cap;i++) {
        if (!wk_readable(str, 0x14 + 2*(size_t)(i+1))) break;
        unsigned short ch = VAL(unsigned short, str, 0x14 + 2*i);
        out[n++] = (ch < 128) ? (char)ch : '?';
    }
    out[n] = 0;
    return n > 0;
}
/* 【v2.11.3 诊断】多点入口钩子。v2.11.2 实测定案：玩家鼠标真实点击待机
 * **完全不经过 OnClickCustom**（钩子零命中），但动作确实执行了 —— 真实
 * 链路在别处。菜单类只有 8 个 OnClickXxx 命令方法，所以链路必是
 * 「指针/点击事件 → InvokeClick → 某个 OnClickXxx」或「→ HandleConfirm」。
 * 本版同时钩 UIButtonEx.InvokeClick（RVA）+ HandleConfirm + 全部 8 个
 * OnClickXxx，一次真实点击即可还原完整链路（含 caller RVA 与按钮 GO 名）。
 * 全部为 0 参实例方法（方法表已核对），detour 签名 (self, methodInfo) 安全。 */
static void menu_probe_log(const char *tag, void *self, void *ra) {
    static int total;
    if (total >= 40) return;
    ++total;
    void *fields = menu_game_fields();
    void *fsm_data = fields ? PTR(fields,0x90) : NULL;
    int slot = (fsm_data && wk_readable(fsm_data,0x44)) ? VAL(int,fsm_data,0x40) : -9;
    void *menu = menu_live();
    int cbi = -9;
    if (menu && wk_readable(menu,0x80)) {
        int off = wk_field_offset(menu,"currentButtonIndex");
        if (off > 0) cbi = VAL(int,menu,(unsigned)off);
    }
    char nm[48] = "";
    if (self && menu && self != menu) menu_comp_go_name(self, nm, sizeof nm);
    unsigned long long rva = ((uintptr_t)ra > (uintptr_t)ga)
                           ? (unsigned long long)((uintptr_t)ra - (uintptr_t)ga) : 0;
    logmsg("PROBE %s: self=0x%llx GO=\"%s\" cbi=%d slot=%d caller=GA+0x%llx",
           tag, (unsigned long long)(uintptr_t)self, nm, cbi, slot, rva);
}
#define MENU_PROBE_HOOK(id, tag)                                        \
    static void *orig_probe_##id;                                       \
    static void hk_probe_##id(void *self, void *mi) {                   \
        menu_probe_log(tag, self, __builtin_return_address(0));          \
        ((void(*)(void*,void*))orig_probe_##id)(self, mi);              \
    }
MENU_PROBE_HOOK(custom,    "OnClickCustom")
MENU_PROBE_HOOK(move,      "OnClickMove")
MENU_PROBE_HOOK(nrlatk,    "OnClickNrlAtk")
MENU_PROBE_HOOK(specskill, "OnClickSpecSkill")
MENU_PROBE_HOOK(magic,     "OnClickMagic")
MENU_PROBE_HOOK(item,      "OnClickItem")
MENU_PROBE_HOOK(status,    "OnClickStatus")
MENU_PROBE_HOOK(next,      "OnClickNext")
MENU_PROBE_HOOK(confirm,   "HandleConfirm")
MENU_PROBE_HOOK(invoke,    "UIButtonEx.InvokeClick")
/* 【v2.11.3 诊断】8 个菜单按钮的 UnityEvent 监听器 dump（不需要任何点击）。
 * v2.11.2 实测定案：真实鼠标点击待机**不经过菜单类任何 OnClickXxx**（入口
 * 钩子零命中）——那点击回调只能挂在 Unity Button 的 onClick 上（2.2.7 把
 * 按钮从 UIButtonEx 换成 UnityEngine.UI.Button）。UnityEvent 的 m_Calls 里
 * 存着 BaseInvokableCall，其 Delegate.method_ptr 就是真正的回调入口：打出来
 * 就能反查「待机到底绑的是谁」，并按同源方式直调（不依赖索引、不依赖名字）。
 * 全程按名解析 + wk_readable 守卫，垃圾指针只打原始 qword，绝不喂 il2cpp API
 * （v2.10.7 闪退教训）。 */
static void menu_dump_btn_event(void *menu) {
    static int done;
    if (done || !menu || !wk_readable(menu,0x10)) return;
    done = 1;
    wk_bind_api();
    static const char *const bf[8] = {
        "btn_Button_Move","btn_Button_NrlAtk","btn_Button_MagicSkill","btn_Button_SpecSkill",
        "btn_Button_Cover","btn_Button_Status","btn_Button_Item","btn_Button_Next"
    };
    const uintptr_t gabase = (uintptr_t)ga;
    for (int b=0;b<8;b++) {
        int boff = wk_field_offset(menu,bf[b]);
        void *btn = (boff>0 && wk_readable(menu,(size_t)boff+8)) ? PTR(menu,(unsigned)boff) : NULL;
        if (!btn || !wk_readable(btn,0x10)) {
            logmsg("BtnEvent %s: off=%d ptr=null", bf[b], boff);
            continue;
        }
        const char *bcls = menu_safe_type_name(btn);
        int eoff = wk_field_offset_ex(PTR(btn,0),"m_OnClick",NULL);
        void *ev = (eoff>0 && wk_readable(btn,(size_t)eoff+8)) ? PTR(btn,(unsigned)eoff) : NULL;
        if (!ev || !wk_readable(ev,0x18)) {
            logmsg("BtnEvent %s: cls=%s m_OnClick@%d ev=null",
                   bf[b], bcls?bcls:"?", eoff);
            continue;
        }
        int coff = wk_field_offset_ex(PTR(ev,0), "m_Calls", NULL);
        void *icl = (coff>0 && wk_readable(ev,(size_t)coff+8)) ? PTR(ev,(unsigned)coff) : NULL;
        /* 【v2.11.5】UnityEventBase.m_Calls 是 InvokableCallList，**不是** List 本体：
         *   ICL+0x10 = m_RuntimeCalls (List<BaseInvokableCall>)
         *   List+0x10 = _items / List+0x18 = _size
         * v2.11.4 少这一层，把 m_PersistentCalls 的对象指针当 size 读，得到垃圾
         * 负数（cb=-268375088）。反汇编 0x4028220（UnityEvent 分派器）印证：
         * `mov rbx,[rcx+0x10]` 之后紧跟 `mov rbx,[rbx+0x20]`（m_ExecutingCalls）。 */
        void *lst = (icl && wk_readable(icl,0x20)) ? PTR(icl,0x10) : NULL;
        int cnt = (lst && wk_readable(lst,0x20)) ? VAL(int,lst,0x18) : -1;
        logmsg("BtnEvent %s: cls=%s btn=0x%llx m_OnClick@%d ev=0x%llx m_Calls@%d cb=%d",
               bf[b], bcls?bcls:"?", (unsigned long long)(uintptr_t)btn, eoff,
               (unsigned long long)(uintptr_t)ev, coff, cnt);
        if (!lst || cnt<=0 || cnt>16 || !wk_readable(lst,0x20)) continue;
        void **items = (void**)PTR(lst,0x10);
        if (!items || !wk_readable(items,(size_t)cnt*sizeof(void*))) {
            logmsg("  %s: cb table unreadable", bf[b]); continue;
        }
        for (int i=0;i<cnt && i<3;i++) {
            void *c = items[i];
            const char *ccls = (c && wk_readable(c,0x10)) ? menu_safe_type_name(c) : NULL;
            logmsg("  %s cb[%d]=0x%llx cls=%s", bf[b], i,
                   (unsigned long long)(uintptr_t)c, ccls?ccls:"-");
            if (!c || !wk_readable(c,0x48)) continue;
            for (int j=0;j<9;j++) {
                unsigned long long v;
                if (!wk_readable((char*)c+j*8,8)) break;
                v = *(unsigned long long*)((char*)c+j*8);
                if (v>=gabase && v<gabase+0x08000000ULL)
                    logmsg("    +0x%02X = 0x%llx (GA+0x%llx)", j*8, v, v-gabase);
                else
                    logmsg("    +0x%02X = 0x%llx", j*8, v);
            }
            /* 委托对象（InvokableCall+0x10 = Delegate）：Delegate+0x10 是
             * method_ptr（原生入口）。逐槽扫，落在 GA 范围的直接换算 —— 比猜
             * 布局稳，布局变了也不会误读。 */
            void *d = PTR(c,0x10);
            if (d && wk_readable(d,0x40)) {
                const char *dcls = menu_safe_type_name(d);
                logmsg("    delegate@0x%llx cls=%s", (unsigned long long)(uintptr_t)d, dcls?dcls:"-");
                for (int j=0;j<7;j++) {
                    unsigned long long v;
                    if (!wk_readable((char*)d+j*8,8)) break;
                    v = *(unsigned long long*)((char*)d+j*8);
                    if (v>=gabase && v<gabase+0x08000000ULL)
                        logmsg("      d+0x%02X = GA+0x%llx", j*8, v-gabase);
                }
            }
        }
    }
}
/* 【v2.11.4】menuBtnList 每项完整 dump：包装对象类名 + 内层组件类名 +
 * GameObject 名 + 内层组件的全部字段值 + 内层类的字段表（一次）。
 * 动因：v2.11.1 靠 GO 名匹配到 idx6 却执行了状态栏 —— 「名字 ↔ 语义」在
 * 2.2.7 已脱钩（legacy NewUIAMenuButton 的 GO 名是旧版遗留）。要看 UIButtonEx
 * 自己有没有 index/type 之类可判据的字段，才能可靠定位待机项。全守卫读。 */
static void menu_dump_list_items(void *menu) {
    static int done;
    if (done || !menu || !wk_readable(menu,0x10)) return;
    done = 1;
    wk_bind_api();
    int loff = wk_field_offset(menu,"menuBtnList");
    if (loff <= 0) { logmsg("ListItems: menuBtnList unresolved"); return; }
    void *list = PTR(menu,(unsigned)loff);
    if (!list || !wk_readable(list,0x20)) { logmsg("ListItems: list null"); return; }
    int cnt = VAL(int,list,0x18);
    void **items = (void**)PTR(list,0x10);
    logmsg("ListItems: count=%d table=0x%llx", cnt, (unsigned long long)(uintptr_t)items);
    if (cnt<=0 || cnt>32) return;
    if (!wk_readable(items,(size_t)cnt*sizeof(void*))) { logmsg("ListItems: table unreadable"); return; }
    void *inner0 = NULL;
    for (int i=0;i<cnt;i++) {
        void *it = items[i];
        char nm[48] = "";
        if (!it || !wk_readable(it,0x20)) {
            logmsg("ListItems[%d] item=0x%llx (unusable)", i, (unsigned long long)(uintptr_t)it);
            continue;
        }
        void *inner = PTR(it,0x18);
        const char *icls = menu_safe_type_name(it);
        const char *ncls = (inner && wk_readable(inner,0x10)) ? menu_safe_type_name(inner) : NULL;
        if (inner && wk_readable(inner,0x10)) menu_comp_go_name(inner, nm, sizeof nm);
        logmsg("ListItems[%d] item=0x%llx cls=%s inner=0x%llx cls=%s GO=\"%s\"",
               i, (unsigned long long)(uintptr_t)it, icls?icls:"-",
               (unsigned long long)(uintptr_t)inner, ncls?ncls:"-", nm);
        if (inner && wk_readable(inner,0x10)) {
            if (!inner0) inner0 = inner;
            menu_dump_obj_fields(inner, "    inner");
        }
    }
    if (inner0 && wk_readable(PTR(inner0,0),8))
        wk_dump_fields(PTR(inner0,0), "ListItems(inner class)");
}
static void menu_install_custom_hook(void *menu) {
    static int state; /* 0=未装 1=成功 -1=失败（失败进 static 仅用于日志节流；
                       * 纯诊断钩子，失败不影响功能，与 v2.10.2 的语义不同） */
    if (state) return;
    state = -1;
    if (!menu || !wk_readable(menu,0x10)) return;
    void *k = PTR(menu,0);
    if (!k) return;
    menu_dump_btn_event(menu); /* 与点击无关的静态证据，先拿到手 */
    menu_dump_list_items(menu);
    struct { const char *name; void *target; void **orig; void *detour; } list[] = {
        {"OnClickCustom",   wk_method_ptr(k,"OnClickCustom",0),   &orig_probe_custom,    (void*)hk_probe_custom},
        {"OnClickMove",     wk_method_ptr(k,"OnClickMove",0),     &orig_probe_move,      (void*)hk_probe_move},
        {"OnClickNrlAtk",   wk_method_ptr(k,"OnClickNrlAtk",0),   &orig_probe_nrlatk,    (void*)hk_probe_nrlatk},
        {"OnClickSpecSkill",wk_method_ptr(k,"OnClickSpecSkill",0),&orig_probe_specskill, (void*)hk_probe_specskill},
        {"OnClickMagic",    wk_method_ptr(k,"OnClickMagic",0),    &orig_probe_magic,     (void*)hk_probe_magic},
        {"OnClickItem",     wk_method_ptr(k,"OnClickItem",0),     &orig_probe_item,      (void*)hk_probe_item},
        {"OnClickStatus",   wk_method_ptr(k,"OnClickStatus",0),   &orig_probe_status,    (void*)hk_probe_status},
        {"OnClickNext",     wk_method_ptr(k,"OnClickNext",0),     &orig_probe_next,      (void*)hk_probe_next},
        {"HandleConfirm",   wk_method_ptr(k,"HandleConfirm",0),   &orig_probe_confirm,   (void*)hk_probe_confirm},
        /* InvokeClick 留空，稍后按名解析填入：硬编码 RVA 在 2.2.7 若被删/搬走
         * 会挂错函数，签名不匹配即崩。解析不到就跳过（unresolved），绝不盲钩。 */
        {"InvokeClick",     NULL,                                 &orig_probe_invoke,    (void*)hk_probe_invoke},
    };
    /* 类名来源两路：常用命名空间直查 → 失败则从 menuBtnList 内层组件反推
     * klass（v2.11.0 dump 实测内层类名就是 UIButtonEx）。 */
    void *uibx = class_by_name("", "UIButtonEx");
    if (!uibx) uibx = class_by_name("UI", "UIButtonEx");
    if (!uibx) uibx = class_by_name("Game.UI", "UIButtonEx");
    if (!uibx) {
        int loff = wk_field_offset(menu,"menuBtnList");
        void *list = loff>0 ? PTR(menu,(unsigned)loff) : NULL;
        if (list && wk_readable(list,0x20)) {
            void **items = (void**)PTR(list,0x10);
            int cnt = VAL(int,list,0x18);
            for (int i=0;i<cnt && i<32 && !uibx;i++) {
                void *it = items[i];
                if (!it || !wk_readable(it,0x20)) continue;
                void *inner = PTR(it,0x18);
                if (!inner || !wk_readable(inner,0x10)) continue;
                const char *nm = menu_safe_type_name(inner);
                if (nm && !strcmp(nm,"UIButtonEx")) uibx = PTR(inner,0);
            }
        }
    }
    if (uibx) list[9].target = wk_method_ptr(uibx,"InvokeClick",0);
    int ok = 0, fail = 0, unresolved = 0;
    char row[700]; int n = 0;
    for (unsigned i = 0; i < sizeof list/sizeof list[0]; i++) {
        const char *st;
        if (!list[i].target) { st = "skip"; ++unresolved; }
        else if (MH_CreateHook(list[i].target, list[i].detour, list[i].orig) != MH_OK) {
            st = "create-fail"; ++fail;
        } else if (MH_EnableHook(list[i].target) != MH_OK) { st = "enable-fail"; ++fail; }
        else { st = "ok"; ++ok; }
        n += snprintf(row + n, sizeof(row) - n, "%s%s=%s", n ? " " : "", list[i].name, st);
    }
    state = 1;
    logmsg("ProbeHooks: %d ok / %d fail / %d skip | %s", ok, fail, unresolved, row);
}
/* 【v2.10.9】空格待机主派发 = HandleConfirm（键盘确认原生完整路径）。
 * v2.10.8 定案：真实点击不走 OnClickCustom —— actor(CharEntity)+0xB4 恒 0、
 * 300 帧无变化，OnClickCustom 是残留内部方法（2.2.7 按钮换成 Unity Button
 * 后，onClick 上注册的是别的回调）。HandleConfirm = menuBtnList[currentButtonIndex]
 * → [+0x18] → InvokeClick，与键盘确认完全同源，游戏自身状态保证一致。
 * 待机项定位：items[i] 与 menu.btn_Button_Cover **指针相等**匹配（零解引用，
 * 不碰元素布局——v2.10.7 的闪退就是布局未验证就解引用）。 */
static bool menu_wait_confirm_dispatch(void *menu, void *input) {
    static int cbi_off=-2, cover_off=-2, list_off=-2;
    if (cbi_off==-2) cbi_off = wk_field_offset(menu,"currentButtonIndex");
    if (cover_off==-2) cover_off = wk_field_offset(menu,"btn_Button_Cover");
    if (list_off==-2) list_off = wk_field_offset(menu,"menuBtnList");
    if (cbi_off<0 || cover_off<0 || list_off<0) {
        static int logged;
        if (!logged){logged=1;logmsg("HandleConfirm route: field offsets unresolved (cbi=%d cover=%d list=%d)",
               cbi_off,cover_off,list_off);}
        return false;
    }
    void *cover = PTR(menu,(unsigned)cover_off);
    void *list = PTR(menu,(unsigned)list_off);
    if (!list || !wk_readable(list,0x20)) return false;
    int count = VAL(int,list,0x18);
    void **items = (void**)PTR(list,0x10);
    if (count<=0 || count>32 || !wk_readable(items,(size_t)count*sizeof(void*))) return false;
    /* 【v2.11.0】第一层匹配：指针相等（v2.10.9 已证明列表项是包装对象，
     * 这两层几乎不可能命中，保留只为零成本兼容）。 */
    int idx = -1, matched_by = 0; /* 1=item 本身 2=+0x18 内层 4=GO 名字含 cover */
    for (int i=0;i<count && idx<0;i++) {
        void *it = items[i];
        if (!it) continue;
        if (it == cover) { idx=i; matched_by=1; break; }
        if (wk_readable(it,0x20) && PTR(it,0x18) == cover) { idx=i; matched_by=2; break; }
    }
    menu_btnlist_probe(menu); /* 一次性原始 dump（成功/失败都留证据） */
    /* 【v2.11.1】主匹配：GameObject 名字。v2.11.0 实测定案：
     *   item[4..7] = NewUIAMenuButton（内层 UIButtonEx）
     *   btn_Button_Cover = Unity Button（0x1d2829d5220）
     * 两套对象体系指针永不相等；按字段序猜 index 4 会执行错误动作（实测
     * 执行了「收起全部选项」）。同一 GameObject 是两者唯一纽带，GO 名字
     * 含 "cover" 的列表项就是待机项。名字 dump 只打一次；匹配不到就
     * fail-closed 不派发。 */
    static bool names_logged;
    if (idx < 0) {
        char covnm[64] = "";
        if (!names_logged && menu_comp_go_name(cover, covnm, sizeof covnm))
            logmsg("HandleConfirm route: cover GO name = \"%s\"", covnm);
        for (int i=0;i<count && idx<0;i++) {
            void *it = items[i];
            void *inner = (it && wk_readable(it,0x20)) ? PTR(it,0x18) : NULL;
            if (!inner) continue;
            char nm[64];
            if (!menu_comp_go_name(inner, nm, sizeof nm)) continue;
            if (!names_logged) logmsg("  item[%d] GO name = \"%s\"", i, nm);
            for (char *p=nm; *p; ++p) if (*p>='A'&&*p<='Z') *p += 32;
            if (strstr(nm, "cover")) { idx=i; matched_by=4; }
        }
        names_logged = true;
        if (idx < 0) {
            static int logged;
            if (!logged){logged=1;logmsg("HandleConfirm route: no item GO name contains \"cover\"; not dispatching (fail-closed)");}
            return false;
        }
    }
    void *fn = wk_method_ptr(PTR(menu,0),"HandleConfirm",0);
    if (!fn) {
        static int logged;
        if (!logged){logged=1;logmsg("HandleConfirm route: method not found by name");}
        return false;
    }
    int prev = VAL(int,menu,(unsigned)cbi_off);
    VAL(int,menu,(unsigned)cbi_off) = idx;
    ((void(*)(void*,void*))fn)(menu,NULL);
    if (wk_readable(input,0x17E)) VAL(bool,input,0x17D)=true;
    {
        void *it = items[idx];
        void *inner = (it && wk_readable(it,0x20)) ? PTR(it,0x18) : NULL;
        logmsg("Wait dispatched via HandleConfirm: BtnList[%d] match=%s (was index %d) item cls=%s inner=0x%llx cls=%s",
               idx, matched_by==1?"item==cover":matched_by==2?"item+0x18==cover":"GO name contains cover",
               prev,
               menu_safe_type_name(it) ? menu_safe_type_name(it) : "-",
               (unsigned long long)(uintptr_t)inner,
               menu_safe_type_name(inner) ? menu_safe_type_name(inner) : "-");
    }
    menu_probe_frames = 300;
    menu_pending_input = NULL;
    return true;
}
static bool menu_tick(void *input,unsigned held7,bool blocked) {
    held7 &= 0x7F;
    if (blocked || !held7) return false;
    MenuContext context;
    if (!menu_safe_context(input,&context)) {
        /* Only reachable while a configured key is held; log at most once per
         * distinct failure point so a held key cannot flood the log. */
        if (config.verbose_log && menu_gate_step != menu_gate_logged) {
            menu_gate_logged = menu_gate_step;
            logmsg("Menu gate rejected: %s", menu_gate_names[menu_gate_step]);
        }
        return false;
    }
    if (menu_dispatched_generation==context.generation) return false;
    /* Deterministic priority: 1,2,3,4,5,6,0. Do NOT fall through to another
       held key when the first requested action is unavailable. */
    unsigned index=0;
    while (!(held7&(1u<<index))) ++index;
    /* 【v2.10.6】主派发 = 菜单类自带的 OnClickXxx 处理器（按名解析，无参）。
     * 实证链：v2.10.5 日志 `diag[4] gameObject inactive` —— 2.2.7 的按钮
     * GameObject 常态非激活（菜单自己驱动 currentButtonIndex），按钮级检查
     * （IsInteractable/activeInHierarchy）会全部拦死；而 OnClick* 与玩家手点、
     * 键盘确认（HandleConfirm）走的是同一份命令入口，且我们持有菜单的 GC 强
     * 句柄，实例始终有效。按钮路径整体降级为兜底。 */
    /* 【v2.11.5】index 6（待机）→ **OnClickNext**（实测定案）。
     * v2.11.4 实机证据：鼠标真实点击界面的「待机」按钮 → 走的是
     * UnityEvent 分派器（PROBE 的 caller=GA+0x40282bc，反汇编 0x4028220 即
     * UnityEventBase.Invoke：`mov rbx,[rcx+0x10]`→`[rbx+0x20]`→`call rax`）
     * → 唯一命中 `PROBE OnClickNext（cbi=7, slot=-1）`。
     * ⇒ 2.2.7 里待机按钮的 onClick 监听器就是 OnClickNext；类字段名
     * （btn_Button_Cover / btn_Button_Next）与 OnClickCustom 是历史遗留，
     * 语义已脱钩。v2.10.6~v2.10.8 三版追的 OnClickCustom 是诱饵：真实点击
     * 永不进入它，它独有的 [actor+0xB4]>0 检查也就永远用不上（实测恒 0）。 */
    static const char *const menu_btn_handler[7] = {
        "OnClickMove", "OnClickNrlAtk", "OnClickSpecSkill",
        "OnClickMagic", "OnClickItem", "OnClickStatus", "OnClickNext"
    };
    {
        void *menu_k = PTR(context.menu,0);
        void *fn = (menu_k && wk_readable(menu_k,8))
                 ? wk_method_ptr(menu_k, menu_btn_handler[index], 0) : NULL;
        if (fn) {
            /* 【v2.10.9】空格待机改走 HandleConfirm 路线（键盘确认同源完整
             * 路径）。v2.10.7/2.10.8 双重定案：直调 OnClickCustom 必被它独有的
             * [actor+0xB4]>0 检查拒绝（CharEntity+0xB4 实测恒 0），真实点击
             * 根本不走它。HandleConfirm 匹配不上待机项时，兜底直接对
             * btn_Button_Cover 组件做 m_OnClick.Invoke（真实注册回调）。 */
            if (index == 6) {
                /* 【v2.11.5】待机恢复正常派发，入口换成 OnClickNext（见
                 * menu_btn_handler[] 注释里的实测证据）。探针/监听器 dump
                 * 继续装（幂等，用于下一版核对按钮↔监听器映射）。 */
                menu_install_custom_hook(context.menu);
            }
            /* 【v2.11.2】待机两条路线（HandleConfirm / m_OnClick）整体停用：
             * 索引与 GO 名字都已证伪（idx4→收起全部、idx6→状态栏），诊断期
             * 只装钩子不派发（见上面 index==6 的提前返回）。符号保留引用，
             * 下一版按真实点击的实测证据复活。 */
            (void)&menu_wait_confirm_dispatch;
            /* 1-5 键：OnClickXxx 直调路径（实测有效，其他功能键全正常） */
            menu_dispatched_generation=context.generation;
            /* 【v2.10.7】派发探针。反汇编证据（26239140）：OnClickXxx 不是直接
             * 执行动作，而是过三道静默检查后写动作槽 [fsm_data+0x40]（-1 空闲 /
             * 1 移动 / 5 道具 / 7 待机）交 FSM 消费。检查 = 冷却 0x9C8690
             * ([+0x3C]>Time) → 资格 0x9C5A90 → actor+0xB4>0，任何一道失败都
             * 无声 return —— 与实机「dispatched 但游戏无反应」吻合。探针读
             * 派发前后槽位区分「没写入（检查拦截）」vs「写了 FSM 没消费」。 */
            int slot_before = -2; float cool_before = -1.0f, tnow = -1.0f;
            int cooling = -1;
            if (context.fsm_data && wk_readable(context.fsm_data, 0x44)) {
                slot_before = VAL(int, context.fsm_data, 0x40);
                cool_before = VAL(float, context.fsm_data, 0x3C);
                tnow = FN(0x4002B00,float,void*)(NULL);
                cooling = FN(0x9C8690,bool,void*,void*)(context.fsm_data, NULL) ? 1 : 0;
            }
            ((void(*)(void*,void*))fn)(context.menu,NULL);
            VAL(bool,input,0x17D)=true;
            int slot_after = (context.fsm_data && wk_readable(context.fsm_data, 0x44))
                           ? VAL(int, context.fsm_data, 0x40) : -2;
            static int probe_logged;
            if (config.verbose_log && probe_logged < 8) {
                ++probe_logged;
                logmsg("Menu shortcut %u dispatched via %s; generation=%llu actionEpoch=%d",
                       index==6?0:index+1, menu_btn_handler[index],
                       (unsigned long long)context.generation, context.action_epoch);
                logmsg("Dispatch probe: slot %d -> %d | cool[+0x3C]=%.2f now=%.2f cooling=%d",
                       slot_before, slot_after, cool_before, tnow, cooling);
            } else if (slot_after == slot_before && probe_logged == 8) {
                probe_logged = 9; /* 拦截成立后只补一句，避免按住刷屏 */
                logmsg("Dispatch probe (throttled): slot unchanged (%d); OnClickXxx checks are rejecting", slot_after);
            }
            if (slot_after == slot_before && index != 6) {
                /* 写入没发生（内部检查拦截或 FSM 同帧消费）。清幂等标记允许
                 * 下帧重试——旧逻辑一次不成同菜单内永远静默，玩家再按没反应
                 * 就是这里漏的。FSM 同帧消费的情况重派发一次也无害。
                 * 【v2.11.5】index 6（OnClickNext）不参与重试：它不写动作槽，
                 * 槽位必然「没变」，若照旧清标记会在按住空格时逐帧重派发 →
                 * 连续跳过多个角色。待机只允许每个菜单实例派发一次。 */
                menu_dispatched_generation = 0;
            } else {
                menu_pending_input = NULL; /* 已成功派发，撤掉挂起请求 */
            }
            menu_btnlist_probe(context.menu);
            menu_probe_frames = 300; /* 之后逐帧观察槽位与 +0xB4（值变化才打日志） */
            return true;
        }
        static int handler_missed;
        if (!handler_missed) {
            handler_missed=1;
            logmsg("Menu method %s not found by name; falling back to button path",
                   menu_btn_handler[index]);
        }
    }
    void *ex=menu_eligible_button(context.menu,index);
    if (!ex) {
        if (config.verbose_log && menu_gate_step != menu_btn_logged) {
            menu_btn_logged = menu_gate_step;
            logmsg("Button %u not eligible (cooldown or not clickable right now)",
                   index==6?0:index+1);
        }
        return false;
    }
    /* 【流程 8】先记账再派发（先写幂等表，再处理请求）——原生事件可能重入本模块 */
    menu_dispatched_generation=context.generation;
    /* 【流程 9】【v2.10.5】按类派发：UIButtonEx→InvokeClick；Unity Button→
     * m_OnClick.Invoke()（与鼠标点击同一份回调）。失败则清掉幂等标记，允许重试。 */
    if (!menu_invoke_button(ex)) {
        menu_dispatched_generation=0;
        return false;
    }
    VAL(bool,input,0x17D)=true; /* 标记本帧输入已被菜单消费 */
    logmsg("Menu shortcut %u dispatched; generation=%llu actionEpoch=%d",index==6?0:index+1,
        (unsigned long long)context.generation,context.action_epoch);
    return true;
}
