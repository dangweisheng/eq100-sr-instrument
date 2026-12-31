import Java from 'frida-java-bridge';

// 2026-12-28 autoivi guard v2 (park handover):
//  正常模式(仪表 SR 模式, park_mode 文件不存在):
//   - 车机"辅助行车"(SplashDrivingActivity.c): 只 finish, 不拉起 AutoActivity (车机不分屏)
//   - AutoActivity.f / manager.d.c: 除 null/AUTO_NONE 外全部拦截 (不在虚拟屏切泊车/倒车/driving 布局)
//   - 若请求是 TARGET 泊车类 (AUTO_PARKING_*): 额外写 /data/local/dsh/park_req
//       -> 看门狗把 SR 管线停掉 (SrVd/autoivi/host), 让 autoivi 回主屏按原厂流程显示泊车界面(车机显示)
//  泊车模式(park_mode 文件存在, autoivi 在主屏):
//   - 放行泊车布局 (AutoActivity.f / manager.d.c)
//   - 拦住 driving 布局请求 / 辅助行车 -> 写 /data/local/dsh/park_exit, 看门狗重建 SR 管线回仪表
Java.perform(function () {
    const TAG = '[guard] ';
    const PARK_REQ = '/data/local/dsh/park_req';
    const PARK_MODE = '/data/local/dsh/park_mode';
    const PARK_EXIT = '/data/local/dsh/park_exit';
    const RELAYOUT = '/data/local/dsh/relayout';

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
    function readMode(intent) {
        try {
            const a = intent.getStringExtra('mode');
            if (a !== null && a !== undefined) return '' + a;
        } catch (e) {}
        try {
            return s(intent.getSerializableExtra('mode'));
        } catch (e2) {}
        return null;
    }
    function isParking(v) { return !!v && v.indexOf('PARKING') >= 0; }
    function isDriving(v) { return !!v && v.indexOf('DRIVING') >= 0; }

    // 1) 车机"辅助行车"入口
    try {
        const SD = Java.use('com.dji.autoivi.ui.SplashDrivingActivity');
        const c = SD.c.overload('com.dji.autoivi.ui.SplashDrivingActivity');
        c.implementation = function (self) {
            if (fileExists(PARK_MODE)) {
                console.log(TAG + 'park mode: SplashDrivingActivity.c -> park_exit + finish');
                touch(PARK_EXIT);
            } else {
                console.log(TAG + 'block SplashDrivingActivity.c (head-unit 辅助行车 entry)');
            }
            try { self.finish(); } catch (e) { console.log(TAG + 'finish err: ' + e); }
        };
        console.log(TAG + 'hooked SplashDrivingActivity.c');
    } catch (e) { console.log(TAG + 'hook SplashDrivingActivity.c failed: ' + e); }

    // 2) AutoActivity 布局切换入口 f(Intent)
    try {
        const AA = Java.use('com.dji.autoivi.ui.AutoActivity');
        const f = AA.f.overload('android.content.Intent');
        f.implementation = function (intent) {
            let mode = readMode(intent);
            if (mode === null || mode === 'AUTO_NONE') {
                return this.f(intent);
            }
            const inPark = fileExists(PARK_MODE);
            if (inPark) {
                if (isDriving(mode)) {
                    console.log(TAG + 'park mode: block driving layout: ' + mode + ' -> park_exit');
                    touch(PARK_EXIT);
                    return;
                }
                console.log(TAG + 'park mode: allow layout: ' + mode);
                return this.f(intent);
            }
            if (mode === 'AUTO_DRIVING_IN_APP') {
                // 2026-12-28 17:50: park 退出重建后新 autoivi 可能落在泊车布局,
                // 它自己会请求切回 AUTO_DRIVING_IN_APP — 放行并让看门狗重做 resize/setres
                console.log(TAG + 'allow driving layout switch: ' + mode + ' -> relayout');
                touch(RELAYOUT);
                const r = this.f(intent);
                requestGeoFix();
                return r;
            }
            console.log(TAG + 'block layout switch: ' + mode);
            if (isParking(mode)) {
                console.log(TAG + 'park req (AutoActivity.f ' + mode + ')');
                touch(PARK_REQ);
            }
            return;
        };
        console.log(TAG + 'hooked AutoActivity.f');
        // Re-attach the top-left clock when AutoActivity is (re)created/resumed after guard attach.
        try {
            const or = AA.onResume.overload();
            or.implementation = function () {
                const r = or.call(this);
                requestGeoFix();
                return r;
            };
            console.log(TAG + 'hooked AutoActivity.onResume');
        } catch (e) { console.log(TAG + 'hook AutoActivity.onResume failed: ' + e); }
        try {
            const oc = AA.onCreate.overload('android.os.Bundle');
            oc.implementation = function (b) {
                const r = oc.call(this, b);
                requestGeoFix();
                return r;
            };
            console.log(TAG + 'hooked AutoActivity.onCreate');
        } catch (e) { console.log(TAG + 'hook AutoActivity.onCreate failed: ' + e); }
    } catch (e) { console.log(TAG + 'hook AutoActivity.f failed: ' + e); }

    // 3) 泊车状态机入口 manager.d.c(LayoutType)
    try {
        const D = Java.use('com.dji.autoivi.manager.d');
        const c = D.c.overload('com.dji.autoivi.data.LayoutType');
        c.implementation = function (lt) {
            let v = null;
            try { v = s(lt); } catch (e) {}
            if (v === null || v === 'AUTO_NONE') {
                return this.c(lt);
            }
            if (fileExists(PARK_MODE)) {
                console.log(TAG + 'park mode: allow manager.d.c: ' + v);
                return this.c(lt);
            }
            if (v === 'AUTO_DRIVING_IN_APP') {
                console.log(TAG + 'allow driving layout: ' + v + ' -> relayout');
                touch(RELAYOUT);
                return this.c(lt);
            }
            console.log(TAG + 'block manager.d.c: ' + v);
            if (isParking(v)) {
                console.log(TAG + 'park req (manager.d.c ' + v + ')');
                touch(PARK_REQ);
            }
            return;
        };
        console.log(TAG + 'hooked manager.d.c');
    } catch (e) { console.log(TAG + 'hook manager.d.c failed: ' + e); }

    // ===== v3 (2026-12-28 晚) =====
    // A) 激活辅助行车后 OEM 会把自己的布局重新套回: auto_3d_layout 的 LP 回到原值 / 位置回到
    //    y=201 (只在屏幕下半部, 照片 5c49ef45...), 而平时 resize.js 把 LP 设成 1280x480 且
    //    loc 拉到 (0,0) 的修正被覆盖。 -> 每 400ms 主线程复检并重新套用 (同 resize.js 的手法),
    //    还不行就 requestLayout。
    // B) SR 自带的 6 个 dashboard 图标(道路限速/最高限速/驾驶状态等)在激活后出现在左上角,
    //    和原厂仪表的图标重复。 -> hook View.setVisibility 让它们永远保持 INVISIBLE(4) (它们
    //    未激活时本来就是 4), 再周期复检一遍 (防 alpha 之类绕过)。
    const ID_3D = 0x7f090051;
    const ID_FL = 0x7f0901c1;
    const FL_X = 102, FL_Y = -401;
    const SR_ICON_IDS = [0x7f09023e, 0x7f090240, 0x7f09023c, 0x7f09023f, 0x7f090239, 0x7f09023d];
    const SR_ICON_SET = {};
    for (let i = 0; i < SR_ICON_IDS.length; i++) SR_ICON_SET[SR_ICON_IDS[i]] = true;
    // 2026-12-31: SR-native traffic light widget (auto_iv_traffic_light +
    // auto_iv_traffic_light_direction + auto_tv_traffic_light_timer) is a sibling of
    // auto_3d_layout inside root_view. Fullscreen adaptation only moves auto_3d_layout to
    // (0,0) 1280x480, so these three keep root_view's old layout slot and land off-screen at
    // x=1302,y=-102 (root_view is at 102,-401). Restore the original SR top-right slot:
    // screen x=1200..1260, y=98..208 (60x110, right margin 20, top 98). Move all three by
    // the same delta so direction-arrow and centered countdown relationships stay intact.
    const ID_TRAFFIC = 0x7f09009a;
    const TRAFFIC_IDS = [0x7f09009a, 0x7f09009b, 0x7f090110];
    const TRAFFIC_X = 1200, TRAFFIC_Y = 98;

    try {
        const ViewCls = Java.use('android.view.View');
        const setVis = ViewCls.setVisibility.overload('int');
        setVis.implementation = function (vis) {
            let id = 0;
            try { id = this.getId(); } catch (e) {}
            if (id && SR_ICON_SET[id]) {
                // 辅助行车激活时 OEM 会把这些 SR 图标 setVisibility(0) -> 这时顺便让主线程校正一次布局
                if (vis !== 4) requestGeoFix();
                return; // 保持 INVISIBLE, 吞掉 OEM 的显示请求
            }
            return setVis.call(this, vis);
        };
        console.log(TAG + 'hooked View.setVisibility (SR dashboard icons keep hidden)');
    } catch (e) { console.log(TAG + 'hook View.setVisibility failed: ' + e); }

    function placeTrafficLight(act) {
        try {
            if (fileExists(PARK_MODE)) return;
            const ViewV = Java.use('android.view.View');
            var rawLight = act.findViewById(ID_TRAFFIC);
            if (rawLight === null) return;
            var light = Java.cast(rawLight, ViewV);
            if (light.getWidth() <= 0 || light.getHeight() <= 0) return;
            var loc = light.getLocationOnScreen();
            var dx = TRAFFIC_X - loc[0];
            var dy = TRAFFIC_Y - loc[1];
            if (dx === 0 && dy === 0) return;
            for (let i = 0; i < TRAFFIC_IDS.length; i++) {
                var rawT = act.findViewById(TRAFFIC_IDS[i]);
                if (rawT === null) continue;
                var tv = Java.cast(rawT, ViewV);
                tv.setTranslationX(tv.getTranslationX() + dx);
                tv.setTranslationY(tv.getTranslationY() + dy);
            }
            var l2 = light.getLocationOnScreen();
            console.log(TAG + 'traffic: moved to loc=' + l2[0] + ',' + l2[1] +
                ' size=' + light.getWidth() + 'x' + light.getHeight() +
                ' dx=' + dx + ' dy=' + dy);
        } catch (e) { console.log(TAG + 'traffic move err: ' + e); }
    }

    function geoAndIcons(act) {
        try {
            // 注意: act.findViewById() 返回的 wrapper 只带 Object 方法 (getLayoutParams 为
            // undefined) -> 必须先 Java.cast 到 android.view.View
            var ViewV = Java.use('android.view.View');
            // 辅助行车激活时 OEM 会把 fl 挪回 (0,0), 同时 auto_3d_layout 的 top=201 -> 画面只占
            // 下半屏, 6 个 SR 图标(相对 fl 定位)也跟着露到左上角。先拉回 fl, 再拉回 auto_3d。
            var rawFl = act.findViewById(ID_FL);
            if (rawFl !== null) {
                var fl = Java.cast(rawFl, ViewV);
                var flLoc = fl.getLocationOnScreen();
                if (flLoc[0] !== FL_X || flLoc[1] !== FL_Y) {
                    console.log(TAG + 'geo: fl_auto_layout loc=' + flLoc[0] + ',' + flLoc[1] +
                        ' size=' + fl.getWidth() + 'x' + fl.getHeight() +
                        ' -> back to ' + FL_X + ',' + FL_Y);
                    fl.setTranslationX(fl.getTranslationX() + (FL_X - flLoc[0]));
                    fl.setTranslationY(fl.getTranslationY() + (FL_Y - flLoc[1]));
                    fl.requestLayout();
                }
            }
            var raw = act.findViewById(ID_3D);
            var v = raw === null ? null : Java.cast(raw, ViewV);
            if (v !== null) {
                let changed = false;
                const lp = v.getLayoutParams();
                if (lp !== null) {
                    const w = lp.width.value, h = lp.height.value;
                    if (w !== 1280 || h !== 480) {
                        lp.width.value = 1280;
                        lp.height.value = 480;
                        v.setLayoutParams(lp);
                        changed = true;
                        console.log(TAG + 'geo: LP ' + w + 'x' + h + ' -> 1280x480');
                    }
                }
                const loc = v.getLocationOnScreen();
                if (loc[0] !== 0 || loc[1] !== 0) {
                    console.log(TAG + 'geo: auto_3d_layout loc=' + loc[0] + ',' + loc[1] +
                        ' size=' + v.getWidth() + 'x' + v.getHeight() + ' -> shift to 0,0');
                    v.setTranslationX(v.getTranslationX() - loc[0]);
                    v.setTranslationY(v.getTranslationY() - loc[1]);
                    changed = true;
                }
                if (changed) {
                    v.requestLayout();
                    try { act.getWindow().getDecorView().requestLayout(); } catch (e2) {}
                    const l2 = v.getLocationOnScreen();
                    console.log(TAG + 'geo: fixed loc=' + l2[0] + ',' + l2[1] +
                        ' size=' + v.getWidth() + 'x' + v.getHeight());
                }
                // 2026-12-31: adding the clock TextView into ContentFrameLayout triggers a top-level
                // relayout; the Unity SurfaceView layer can then sit at the pre-translation layout
                // origin (102,-200), leaving the left ~102px strip without SR. Re-requesting layout
                // on the 3D container after attachments/layout changes makes SurfaceView.updateSurface
                // move the surface layer back to (0,0) 1280x480 (verified via SurfaceFlinger pos).
                try { v.requestLayout(); } catch (e5) {}
            }
            for (let i = 0; i < SR_ICON_IDS.length; i++) {
                try {
                    var rawIv = act.findViewById(SR_ICON_IDS[i]);
                    if (rawIv !== null) {
                        var iv = Java.cast(rawIv, ViewV);
                        if (iv.getVisibility() !== 4) iv.setVisibility(4);
                        if (iv.getAlpha() !== 0) iv.setAlpha(0);
                    }
                } catch (e3) {}
            }
            try { placeTrafficLight(act); } catch (eT) { console.log(TAG + 'traffic err: ' + eT); }
            try { ensureClock(act); } catch (e4) { console.log(TAG + 'ensureClock err: ' + e4); }
        } catch (e) { console.log(TAG + 'geo/icon err: ' + e + ' | ' + (e.stack || '')); }
    }

    // ===== v4 (2026-12-28 20:50): 去掉 400ms 轮询 =====
    //  v3 的 setInterval(400ms){ Java.choose + Java.scheduleOnMainThread } 高频骚扰 autoivi,
    //  导致 Unity/V8 反复 fatal ("verification.cc: GC tried to mark invalid reference";
    //  20:13:26 / 20:23:22 / 20:39:52 三次, 崩后 SrVd 不再收到帧 -> 仪表 SR 画面自动退出)。
    //  改成事件触发: 辅助行车激活时 SR 图标会被请求 setVisibility(0), AutoActivity.f 也会切
    //  AUTO_DRIVING_IN_APP -> 用 android.os.Handler.postDelayed(Runnable) 在 +200/+800/+2000ms
    //  各校正一次布局 (走正常 main looper 消息队列, 不用 frida 的 epoll_wait hook 版 scheduleOnMainThread)。
    let mainHandler = null;
    let geoRunnable = null;
    let lastGeoReq = 0;

    function doGeoFixNow() {
        try {
            let done = false;
            Java.choose('com.dji.autoivi.ui.AutoActivity', {
                onMatch: function (act) {
                    if (done) return 'stop';
                    done = true;
                    try { geoAndIcons(act); } catch (e) {}
                    return 'stop';
                },
                onComplete: function () {}
            });
        } catch (e) { console.log(TAG + 'geo fix err: ' + e); }
    }

    function requestGeoFix() {
        try {
            const now = Date.now();
            if (now - lastGeoReq < 600) return;
            lastGeoReq = now;
            if (mainHandler === null) {
                const Handler = Java.use('android.os.Handler');
                const Looper = Java.use('android.os.Looper');
                mainHandler = Handler.$new(Looper.getMainLooper());
            }
            if (geoRunnable === null) {
                const Rcls = Java.registerClass({
                    name: 'com.dsh.autoivi.GeoFixRunnable' + (Date.now() % 100000),
                    implements: [Java.use('java.lang.Runnable')],
                    methods: {
                        run: function () { doGeoFixNow(); }
                    }
                });
                geoRunnable = Rcls.$new();
            }
            mainHandler.postDelayed(geoRunnable, 200);
            mainHandler.postDelayed(geoRunnable, 800);
            mainHandler.postDelayed(geoRunnable, 2000);
            console.log(TAG + 'requestGeoFix posted (+200/+800/+2000ms)');
        } catch (e) { console.log(TAG + 'requestGeoFix err: ' + e); }
    }
    console.log(TAG + 'v4: event-driven geo fix (no 400ms poller) ready');

    // 2026-12-31: clean-camera warning card (CameraNeedCleanLayout, 298x318dp) is added into
    // auto_fl_camera_need_clean (id 0x7f09008b) at layout_marginTop=270dp in the 1280x882
    // auto layout. Because fl_auto_layout is shifted up 401px for the 1280x480 SR window,
    // the card's top 131px were clipped off-screen ("请清洁摄像头" panel truncated).
    // Translate the container +212px so the card becomes centered in the visible 480px
    // area (local y 482..800 -> screen y 81..399).
    const CLEAN_FL_ID = 0x7f09008b;
    const CLEAN_FL_Y = 212;
    function fixCleanContainer(parent) {
        try {
            if (parent === null || parent === undefined) return;
            const ViewV = Java.use('android.view.View');
            var v = Java.cast(parent, ViewV);
            if (v.getId() !== CLEAN_FL_ID) return;
            if (v.getTranslationY() !== CLEAN_FL_Y) {
                v.setTranslationY(CLEAN_FL_Y);
                console.log(TAG + 'clean-camera container translationY -> ' + CLEAN_FL_Y);
            }
        } catch (e) { console.log(TAG + 'clean-camera fix err: ' + e); }
    }
    try {
        const CNCL = Java.use('com.dji.auto.ui.driving.CameraNeedCleanLayout');
        const olc = CNCL.onLayoutCreate.overload('android.view.ViewGroup');
        olc.implementation = function (parent) {
            const r = olc.call(this, parent);
            fixCleanContainer(parent);
            return r;
        };
        console.log(TAG + 'hooked CameraNeedCleanLayout.onLayoutCreate');
    } catch (e) { console.log(TAG + 'hook CameraNeedCleanLayout failed: ' + e); }

    // ===== 2026-12-31: top-left clock overlay (mock: x=26,y=10 on 1280x480, 34px condensed) =====
    // 2026-12-31 16:0x: 修复“SR 左侧缺一块长方形”。把 TextView 加到 AutoActivity 的内容视图
    // （甚至 DecorView）都会让 SurfaceFlinger/HWUI 的 SurfaceView 挖孔失效，窗口底色 #1c1e36
    // 盖住左侧 [0,0,102,350]（移到 DecorView 后变成 [26,0,102,280]）。改为独立的透明悬浮
    // 窗口（TYPE_APPLICATION_OVERLAY, PixelFormat.TRANSLUCENT, 100x40 @ (26,10)，不抢焦点/
    // 不接触摸），不进入 Activity 视图树、不触发它的 relayout，SR 帧恢复完整 1280x480。
    // 标题必须是独立名字 dsh_clock_overlay：看门狗按 AutoActivity 窗口名匹配 'Requested w='
    // 防窗口漂移，之前未设标题导致悬浮窗被误判 w=100 h=40 并重建管线。
    // 只有分钟变化时重绘这 100x40 小窗，开销可忽略，不占投屏编码/帧率。
    const CLOCK_TAG = 'dsh_clock';
    const CLOCK_ID_CONTENT = 0x01020002; // android.R.id.content
    const CLOCK_X = 26.0;
    const CLOCK_Y = 10.0;
    const CLOCK_SIZE_PX = 34.0;
    const CLOCK_WIN_TITLE = 'dsh_clock_overlay';
    let clockView = null;
    let clockActHash = 0;
    let clockLastText = '';
    let clockLastDay = -1;
    let clockTickerStarted = false;
    let clockRunnable = null;
    let skinInst = null;

    function getSkinInst() {
        if (skinInst !== null) return skinInst;
        try {
            Java.choose('com.dji.base.skin.SkinProxy', {
                onMatch: function (inst) {
                    skinInst = inst;
                    return 'stop';
                },
                onComplete: function () {}
            });
        } catch (e) {}
        return skinInst;
    }

    function isDayTheme() {
        // SkinProxy.a() is an instance method on the singleton static field `a`; accessing
        // Java.use(...).b.value fails because obfuscated method/field names collide. Use
        // Java.choose once to cache the singleton, then call a() (true=DAY, false=NIGHT).
        try {
            const inst = getSkinInst();
            if (inst !== null) return !!inst.a();
        } catch (e1) {}
        return clockLastDay < 0 ? false : clockLastDay === 1;
    }

    function currentHHMM() {
        const d = new Date();
        const hh = d.getHours(), mm = d.getMinutes();
        return (hh < 10 ? '0' : '') + hh + ':' + (mm < 10 ? '0' : '') + mm;
    }

    function updateClockStyle(force) {
        if (clockView === null) return;
        try {
            const txt = currentHHMM();
            if (force || txt !== clockLastText) {
                const JStr = Java.use('java.lang.String');
                clockView.setText.overload('java.lang.CharSequence').call(clockView, JStr.$new(txt));
                clockLastText = txt;
            }
            const day = isDayTheme();
            const dayInt = day ? 1 : 0;
            if (force || dayInt !== clockLastDay) {
                const Color = Java.use('android.graphics.Color');
                const colorStr = day ? '#202836' : '#ECF0F7';
                const colorInt = Color.parseColor(colorStr);
                clockView.setTextColor.overload('int').call(clockView, colorInt);
                clockLastDay = dayInt;
                console.log(TAG + 'clock: theme=' + (day ? 'DAY' : 'NIGHT') + ' color=' + colorStr);
            }
        } catch (e) { console.log(TAG + 'clock style err: ' + e); }
    }

    function startClockTicker() {
        if (clockTickerStarted) return;
        try {
            if (mainHandler === null) {
                const Handler = Java.use('android.os.Handler');
                const Looper = Java.use('android.os.Looper');
                mainHandler = Handler.$new(Looper.getMainLooper());
            }
            if (clockRunnable === null) {
                const Rcls = Java.registerClass({
                    name: 'com.dsh.autoivi.ClockTickRunnable' + (Date.now() % 100000),
                    implements: [Java.use('java.lang.Runnable')],
                    methods: {
                        run: function () { clockTick(); }
                    }
                });
                clockRunnable = Rcls.$new();
            }
            clockTickerStarted = true;
            mainHandler.postDelayed(clockRunnable, 1000);
            console.log(TAG + 'clock: ticker started');
        } catch (e) { console.log(TAG + 'clock ticker start err: ' + e); }
    }

    function ensureClock(act) {
        try {
            if (act === null || act === undefined) return;
            if (fileExists(PARK_MODE)) return;
            let actHash = 0;
            try { actHash = act.hashCode(); } catch (e0) {}
            if (clockView !== null && actHash === clockActHash) {
                try {
                    if (clockView.getParent() !== null) {
                        startClockTicker();
                        return;
                    }
                } catch (e1) {}
            }
            // 2026-12-31 16:0x: 不再把时钟塞进内容视图/DecorView（会破坏 SurfaceView 挖孔导致
            // 左侧 #1c1e36 缺块），改为独立透明悬浮窗口；窗口本身定位在 (CLOCK_X, CLOCK_Y)，
            // TextView 内部保持 0,0（不能再 setX/setY，否则会二次偏移并被 100px 窗口裁切）。
            const TextView = Java.use('android.widget.TextView');
            let tv = null;
            tv = TextView.$new(act);
            try { tv.setTag(CLOCK_TAG); } catch (e3) {}
            const Typeface = Java.use('android.graphics.Typeface');
            let tf = null;
            try { tf = Typeface.create('sans-serif-condensed', Typeface.BOLD.value); } catch (e4) {}
            if (tf !== null) tv.setTypeface.overload('android.graphics.Typeface').call(tv, tf);
            tv.setTextSize.overload('int', 'float').call(tv, 2, CLOCK_SIZE_PX); // 2 = COMPLEX_UNIT_PX
            tv.setIncludeFontPadding(false);
            tv.setPadding(0, 0, 0, 0);
            try { tv.setFontFeatureSettings('tnum'); } catch (e5) {}
            try { tv.setSingleLine(true); } catch (e6) {}
            tv.setClickable(false);
            tv.setFocusable(false);
            tv.setFocusableInTouchMode(false);
            tv.setLongClickable(false);
            try { tv.setImportantForAccessibility(2); } catch (e7) {} // NO
            try { tv.setElevation(0.0); } catch (e8) {}
            const WLP = Java.use('android.view.WindowManager$LayoutParams');
            const WMI = Java.use('android.view.WindowManagerImpl');
            const JStr = Java.use('java.lang.String');
            // TYPE_APPLICATION_OVERLAY=2038；FLAG_NOT_FOCUSABLE(8)|FLAG_NOT_TOUCHABLE(16)|
            // FLAG_LAYOUT_NO_LIMITS(512)|FLAG_LAYOUT_IN_SCREEN(256)=0x318；TRANSLUCENT=-3
            const lp = WLP.$new(100, 40, CLOCK_X, CLOCK_Y, 2038, 0x318, -3);
            try { lp.gravity.value = 51; } catch (eG) {} // Gravity.LEFT | Gravity.TOP
            try { lp.alpha.value = 1.0; } catch (eA) {}
            try {
                lp.setTitle.overload('java.lang.CharSequence').call(lp, JStr.$new(CLOCK_WIN_TITLE));
            } catch (eT) {}
            const wm = act.getWindowManager();
            WMI.addView.overload('android.view.View', 'android.view.ViewGroup$LayoutParams').call(wm, tv, lp);
            clockView = tv;
            clockActHash = actHash;
            clockLastText = '';
            clockLastDay = -1;
            updateClockStyle(true);
            console.log(TAG + 'clock: overlay attached title=' + CLOCK_WIN_TITLE +
                ' x=' + CLOCK_X + ' y=' + CLOCK_Y + ' size=' + CLOCK_SIZE_PX +
                ' view=' + tv.getClass().getName());
            startClockTicker();
        } catch (e) { console.log(TAG + 'clock attach err: ' + e + ' | ' + (e.stack || '')); }
    }

    function clockTick() {
        try {
            if (clockView !== null) {
                let detached = false;
                try { detached = (clockView.getParent() === null); } catch (e0) {}
                if (detached) {
                    clockView = null;
                    clockActHash = 0;
                    requestGeoFix();
                } else {
                    updateClockStyle(false);
                }
            }
        } catch (e) { console.log(TAG + 'clock tick err: ' + e); }
        try {
            if (mainHandler !== null && clockRunnable !== null) mainHandler.postDelayed(clockRunnable, 1000);
        } catch (e2) {}
    }

    // attach to the already-running AutoActivity (guard is attached after Activity creation)
    requestGeoFix();
});
