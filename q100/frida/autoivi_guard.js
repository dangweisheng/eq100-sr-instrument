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

    function geoAndIcons(act) {
        try {
            // 注意: act.findViewById() 返回的 wrapper 只带 Object 方法 (getLayoutParams 为
            // undefined) -> 必须先 Java.cast 到 android.view.View
            var ViewV = Java.use('android.view.View');
            // 2026-12-28 20:05: fl_auto_layout (0x7f0901c1) 正常态 loc=102,-401 (size 1280x882)。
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
                    if (w !== 1024 || h !== 384) {
                        lp.width.value = 1024;
                        lp.height.value = 384;
                        v.setLayoutParams(lp);
                        changed = true;
                        console.log(TAG + 'geo: LP ' + w + 'x' + h + ' -> 1024x384');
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
});
