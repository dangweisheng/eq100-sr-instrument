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
                    lp.width.value = 1024;
                    lp.height.value = 384;
                    v.setLayoutParams(lp);
                    console.log("[JS] setLayoutParams done");
                } catch (e) {
                    console.log("[JS] err: " + e + "\n" + (e.stack || ""));
                }
            });
            // 2026-12-28: virtual display is now 1024x384 (was 1818x882) -> the OEM layout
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
                    } catch (e) { console.log("[JS] fix err: " + e); }
                });
            }, 900);
        },
        onComplete: function () { console.log("[JS] choose complete"); }
    });
});
