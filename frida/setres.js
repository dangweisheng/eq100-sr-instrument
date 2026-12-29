import 'frida-il2cpp-bridge';

Il2Cpp.perform(() => {
    try {
        var scr = Il2Cpp.domain.assembly("UnityEngine.CoreModule").image.class("UnityEngine.Screen");
        var gw = scr.method("get_width"), gh = scr.method("get_height");
        console.log("[JS] before: " + gw.invoke() + "x" + gh.invoke());
        try {
            var m = scr.method("SetResolution").overload("System.Int32", "System.Int32", "System.Boolean");
            console.log("[JS] calling SetResolution(1024,384,false) ...");
            m.invoke(1024, 384, false);
            console.log("[JS] invoked. after: " + gw.invoke() + "x" + gh.invoke());
        } catch (e) { console.log("[JS] SetResolution err: " + e + "\n" + (e.stack || "")); }
    } catch (e) { console.log("[JS] err: " + e + "\n" + (e.stack || "")); }
});
