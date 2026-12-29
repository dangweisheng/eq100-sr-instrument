import Java from 'frida-java-bridge';

// 2026-12-28 mms guard (进程 com.example.multimanagerservice, uid system):
//   车机点"辅助行车" -> launcher SplitManager / systemui SplitMode
//     -> IMultiManager.startMultiWindowActivity(Intent{AutoActivity, mode=AUTO_DRIVING_IN_APP})
//     -> MultiManagerService 进入分屏 (SvMultiManager.enterSplitScreenMode) -> 分屏把虚拟屏上的 AutoActivity 拉成 1920x1080
//     -> 看门狗 window drift 杀 SrVd(移除虚拟屏) -> system_server 在 handleDisplayRemoved 时崩 (split-screen stack 冲突)
//   修复: 非泊车模式下, 把 autoivi 的 AUTO_DRIVING_IN_APP / AUTO_DRIVING_MOD_ROUTE_PAGE 分屏请求直接丢弃, 车机不分屏、不拉起 AutoActivity,
//         仪表 SR 管线保持不动。泊车模式(park_mode 文件存在)下放行, 由 autoivi guard 的 park_exit 状态机接管。
Java.perform(function () {
    const TAG = '[mmsguard] ';
    const PARK_MODE = '/data/local/dsh/park_mode';
    const PARK_EXIT = '/data/local/dsh/park_exit';

    function fileExists(p) {
        try { return Java.use('java.io.File').$new(p).exists(); } catch (e) { return false; }
    }
    function touch(p) {
        try {
            const f = Java.use('java.io.File').$new(p);
            if (!f.exists()) f.createNewFile();
            return true;
        } catch (e) { console.log(TAG + 'touch ' + p + ' err: ' + e); return false; }
    }
    function s(x) {
        if (x === null || x === undefined) return null;
        try {
            let t = '' + x;
            if (t.indexOf('[object') < 0) return t;
            try { t = '' + Java.use('java.lang.String').valueOf(x); } catch (e2) {}
            return t;
        } catch (e) { return '?'; }
    }
    function compPkg(intent) {
        try {
            const c = intent.getComponent();
            if (c === null) return null;
            return '' + c.getPackageName();
        } catch (e) { return null; }
    }
    function readMode(intent) {
        try {
            const a = intent.getStringExtra('mode');
            if (a !== null && a !== undefined) return '' + a;
        } catch (e) {}
        try { return s(intent.getSerializableExtra('mode')); } catch (e2) {}
        return null;
    }

    try {
        const S1 = Java.use('com.example.multimanagerservice.MultiManagerService$1');
        const sm = S1.startMultiWindowActivity.overload('android.content.Intent');
        sm.implementation = function (intent) {
            let pkg = null, mode = null;
            try { pkg = compPkg(intent); mode = readMode(intent); } catch (e) {}
            if (pkg === 'com.dji.autoivi' && mode !== null &&
                (mode.indexOf('AUTO_DRIVING_IN_APP') >= 0 || mode.indexOf('AUTO_DRIVING_MOD_ROUTE_PAGE') >= 0)) {
                if (fileExists(PARK_MODE)) {
                    // 泊车模式下车机点"辅助行车": 不能让系统进分屏 (splitscreen 窗口残留会把虚拟屏
                    // Unity 画面带歪成 538x480)。这里直接丢弃请求并写 park_exit, 让看门狗重建 SR 管线回仪表。
                    touch(PARK_EXIT);
                    console.log(TAG + 'park_mode: block driving split-screen (' + mode + ') -> park_exit');
                    return;
                }
                console.log(TAG + 'block autoivi driving split-screen request: ' + mode + ' (pkg=' + pkg + ')');
                return;
            }
            return sm.call(this, intent);
        };
        console.log(TAG + 'hooked MultiManagerService$1.startMultiWindowActivity');
    } catch (e) {
        console.log(TAG + 'hook startMultiWindowActivity failed: ' + e);
    }

    // 顺带兜住同进程的 enterSplitScreenMode 日志 (不拦截其他应用正常分屏)
    try {
        const S1b = Java.use('com.example.multimanagerservice.MultiManagerService$1');
        const es = S1b.enterSplitScreenMode.overload();
        es.implementation = function () {
            console.log(TAG + 'enterSplitScreenMode() called');
            return es.call(this);
        };
    } catch (e) {
        console.log(TAG + 'hook enterSplitScreenMode failed: ' + e);
    }

    // 2026-12-28 v2: 行车态(动态)下 ACC/辅助行车 激活时, MultiManagerService 收到车辆属性
    //   ADAS_ACC_RUNNING_STATE (0x21405146) 变更 -> PropertyEventListener.onChangeEvent
    //   -> autoEnterSplitScreenModeInAdasMode() -> SvMultiManager.enterSplitScreenMode(intentDrive, ...)
    //   强制中控分屏(辅助行车+导航)。SR 画面已投到仪表, 解除这个"辅助行车 -> 强制分屏"的自动逻辑。
    try {
        const MMS = Java.use('com.example.multimanagerservice.MultiManagerService');
        const adas = MMS.autoEnterSplitScreenModeInAdasMode.overload();
        adas.implementation = function () {
            console.log(TAG + 'block auto ADAS split-screen (autoEnterSplitScreenModeInAdasMode)');
            return;
        };
        console.log(TAG + 'hooked MultiManagerService.autoEnterSplitScreenModeInAdasMode');
    } catch (e) {
        console.log(TAG + 'hook autoEnterSplitScreenModeInAdasMode failed: ' + e);
    }

    // 兜底: 所有"自动进入分屏"汇总到 autoEnterSplitScreenModeManager(intentDrive=autoivi AutoActivity, ...)
    //   只要分屏里含 com.dji.autoivi, 一律丢弃 (MOL/MOL_OPER 等其他自动分屏路径若也带 autoivi 一并挡掉)
    try {
        const MMS2 = Java.use('com.example.multimanagerservice.MultiManagerService');
        const aem = MMS2.autoEnterSplitScreenModeManager.overload('int', 'android.content.Intent', 'android.content.Intent');
        aem.implementation = function (type, a, b) {
            let p1 = null, p2 = null;
            try { p1 = compPkg(a); p2 = compPkg(b); } catch (e) {}
            if (p1 === 'com.dji.autoivi' || p2 === 'com.dji.autoivi') {
                if (fileExists(PARK_MODE)) {
                    console.log(TAG + 'park_mode: pass auto split-screen containing autoivi (type=' + type + ')');
                    return aem.call(this, type, a, b);
                }
                console.log(TAG + 'block auto split-screen containing autoivi (type=' + type + ', ' + p1 + ' + ' + p2 + ')');
                return;
            }
            return aem.call(this, type, a, b);
        };
        console.log(TAG + 'hooked MultiManagerService.autoEnterSplitScreenModeManager');
    } catch (e) {
        console.log(TAG + 'hook autoEnterSplitScreenModeManager failed: ' + e);
    }

    // 诊断: 记录 ADAS_ACC_RUNNING_STATE 属性变化原值
    try {
        const PE = Java.use('com.example.multimanagerservice.MultiManagerService$PropertyEventListener');
        const oc = PE.onChangeEvent.overload('android.car.hardware.CarPropertyValue');
        oc.implementation = function (v) {
            try {
                if (v.getPropertyId() === 0x21405146) {
                    let val = '?';
                    try { val = '' + v.getIntValue(); } catch (e1) {}
                    console.log(TAG + 'ADAS_ACC_RUNNING_STATE changed, value=' + val);
                }
            } catch (e) {}
            return oc.call(this, v);
        };
        console.log(TAG + 'hooked PropertyEventListener.onChangeEvent (ADAS log)');
    } catch (e) {
        console.log(TAG + 'hook PropertyEventListener failed: ' + e);
    }

    // 2026-12-28 v3: MOL 车辆属性变化 -> autoEnterSplitScreenModeInMolMode()/InMolOperMode()
    //   (MOL_OPER_POSNG_CALL_STATE=557929079 / MOL_MAP_ROUTE_CALL_STATE=557929078) 也会自动进分屏。
    //   这两个方法只有 PropertyEventListener 一个调用者, 直接整段拦掉 (泊车模式除外)。
    try {
        const MMS3 = Java.use('com.example.multimanagerservice.MultiManagerService');
        ['autoEnterSplitScreenModeInMolMode', 'autoEnterSplitScreenModeInMolOperMode'].forEach(function (name) {
            const fn = MMS3[name].overload();
            fn.implementation = function () {
                if (fileExists(PARK_MODE)) {
                    console.log(TAG + 'park_mode: pass ' + name + '()');
                    return fn.call(this);
                }
                console.log(TAG + 'block ' + name + '()');
                return;
            };
            console.log(TAG + 'hooked MultiManagerService.' + name);
        });
    } catch (e) {
        console.log(TAG + 'hook Mol/MolOper auto split failed: ' + e);
    }

    // 2026-12-28 v3: 兜底 — MMS 里所有进分屏的路径 (autoEnterSplitScreenModeManager /
    //   enterSplitScreenModeManager / startMultiWindowActivity / $1.enterSplitScreenMode) 最后都汇到
    //   SvMultiManager.enterSplitScreenMode(int, Intent intentDrive, Intent intentNavigation)
    //   -> ISvMultiManager binder -> adapterservice SvMultiService.enterSplitScreenMode。
    //   在这里做总闸: 只要分屏组合里含 com.dji.autoivi (辅助行车) 就丢弃 (泊车模式放行)。
    try {
        const SMM = Java.use('com.desaysv.ivi.platformadapter.app.multi.SvMultiManager');
        const esm = SMM.enterSplitScreenMode.overload('int', 'android.content.Intent', 'android.content.Intent');
        esm.implementation = function (type, a, b) {
            let p1 = null, p2 = null;
            try { p1 = compPkg(a); p2 = compPkg(b); } catch (e) {}
            if (p1 === 'com.dji.autoivi' || p2 === 'com.dji.autoivi') {
                if (fileExists(PARK_MODE)) {
                    console.log(TAG + 'park_mode: pass SvMultiManager.enterSplitScreenMode (' + p1 + ' + ' + p2 + ')');
                    return esm.call(this, type, a, b);
                }
                console.log(TAG + 'BLOCK SvMultiManager.enterSplitScreenMode containing autoivi (' + p1 + ' + ' + p2 + ', type=' + type + ')');
                return false;
            }
            console.log(TAG + 'SvMultiManager.enterSplitScreenMode pass (' + p1 + ' + ' + p2 + ', type=' + type + ')');
            return esm.call(this, type, a, b);
        };
        console.log(TAG + 'hooked SvMultiManager.enterSplitScreenMode');
    } catch (e) {
        console.log(TAG + 'hook SvMultiManager.enterSplitScreenMode failed: ' + e);
    }

    // 2026-12-28 v3: 日志 — enterSplitScreenModeManager 被谁调 (排查手动/其他路径)
    try {
        const MMS4 = Java.use('com.example.multimanagerservice.MultiManagerService');
        const esmgr = MMS4.enterSplitScreenModeManager.overload('int', 'android.content.Intent', 'android.content.Intent');
        esmgr.implementation = function (type, a, b) {
            let p1 = null, p2 = null;
            try { p1 = compPkg(a); p2 = compPkg(b); } catch (e) {}
            console.log(TAG + 'enterSplitScreenModeManager called (' + p1 + ' + ' + p2 + ', type=' + type + ', park=' + fileExists(PARK_MODE) + ')');
            if ((p1 === 'com.dji.autoivi' || p2 === 'com.dji.autoivi') && !fileExists(PARK_MODE)) {
                console.log(TAG + 'BLOCK enterSplitScreenModeManager containing autoivi');
                return;
            }
            return esmgr.call(this, type, a, b);
        };
        console.log(TAG + 'hooked MultiManagerService.enterSplitScreenModeManager');
    } catch (e) {
        console.log(TAG + 'hook enterSplitScreenModeManager failed: ' + e);
    }
});