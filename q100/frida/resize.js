import Java from 'frida-java-bridge';

Java.perform(function () {
    Java.choose("com.dji.auto.ui.AutoLayout", {
        onMatch: function (inst) {
            console.log("[JS] matched " + inst);
            Java.scheduleOnMainThread(function () {
                try {
                    var v = inst["_$_findCachedViewById"](0x7f090051);
                    var lp = v.getLayoutParams();
                    console.log("[JS] before width=" + lp.width.value + " height=" + lp.height.value + " view=" + v.getWidth() + "x" + v.getHeight());
                    lp.width.value = 1280;
                    lp.height.value = 480;
                    v.setLayoutParams(lp);
                    console.log("[JS] setLayoutParams done");
                } catch (e) {
                    console.log("[JS] err: " + e + "\n" + (e.stack || ""));
                }
            });
            // virtual display is native 1280x480 (matches instrument FB 1:1) -> the OEM layout
            // still positions the 3D view at an offset (screen loc was 102,-200). Shift it
            // back to (0,0) after the layout pass so the SR scene fills the whole screen.
            // Note: SurfaceView punch-hole does not follow setTranslation -> requestLayout
            // is required after the shift, otherwise the left 102px stay uncovered.
            setTimeout(function () {
                Java.scheduleOnMainThread(function () {
                    try {
                        var v = inst["_$_findCachedViewById"](0x7f090051);
                        var loc = v.getLocationOnScreen();
                        console.log("[JS] loc=" + loc[0] + "," + loc[1] + " size=" + v.getWidth() + "x" + v.getHeight());
                        if (loc[0] != 0 || loc[1] != 0) {
                            v.setTranslationX(v.getTranslationX() - loc[0]);
                            v.setTranslationY(v.getTranslationY() - loc[1]);
                            var l2 = v.getLocationOnScreen();
                            console.log("[JS] moved loc=" + l2[0] + "," + l2[1]);
                        }
                        v.requestLayout();
                        inst.requestLayout();
                        console.log("[JS] geometry fix requestLayout ok");
                        // 2026-12-31: auto_fl_camera_need_clean is top-margin 270dp in the
                        // 1280x882 auto layout; with fl shifted up 401px the 318px-tall warning
                        // card is clipped above the screen. Shift the container +212px so the
                        // card lands centered in the visible 480px window (local 482..800
                        // -> screen 81..399).
                        try {
                            var c = inst["_$_findCachedViewById"](0x7f09008b);
                            if (c !== null) {
                                var ViewCls = Java.use('android.view.View');
                                var cv = Java.cast(c, ViewCls);
                                cv.setTranslationY(212);
                                console.log("[JS] camera_need_clean container translationY=212");
                            }
                        } catch (e2) { console.log("[JS] clean container fix err: " + e2); }
                    } catch (e) { console.log("[JS] fix err: " + e); }
                });
            }, 900);
        },
        onComplete: function () { console.log("[JS] choose complete"); }
    });
});
