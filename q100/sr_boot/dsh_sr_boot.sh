#!/system/bin/sh
# 2026-12-28: SR -> instrument pipeline autostart + parking handover.
# On boot: rebuild the whole chain that used to be started by hand:
#   SrVd virtual display (1024x384, v6 2026-12-29) -> autoivi AutoActivity on it ->
#   frida resize (1024x384 LP) -> frida setres (Unity SetResolution 1024x384) ->
#   frida guard (block parking layout / head-unit 辅助行车 entry) -> q100_host (cast to instrument).
# Then keep watching: SrVd dead -> rebuild everything; autoivi pid changed -> re-apply hooks;
# guard missing -> re-attach; q100_host dead -> restart.
#
# 2026-12-28 park handover (车机点辅助泊车 -> 车机显示泊车界面, 不再切到仪表):
#   guard 看到 AUTO_PARKING_* 布局请求 -> 写 /data/local/dsh/park_req
#   watchdog: 见 park_req -> 建 park_mode, 停掉整条 SR 管线 (host/autoivi/SrVd)
#             -> autoivi 被系统拉起重启, 在主屏(车机)按原厂流程显示泊车界面
#   park_mode 期间: 只给 autoivi 挂 guard (不做 resize/setres), 等 AutoActivity 窗口消失超过 15s
#             (或 guard 写 park_exit: 用户点了辅助行车 / driving 布局请求) -> 清 park_mode -> 重建 SR 管线
#
# 2026-12-29 v18 (stall self-heal speed-up + diag):
#   - frida CLI keeps its session open after the script finished, so `timeout 25 frida` always
#     burned the full 25 s (2 calls per rebuild = 50 s). frida_run_early kills frida as soon as the
#     success line is in its output (measured 3-4 s), shaved the fixed sleeps -> rebuild ~25-30 s
#     instead of ~80 s.
#   - frame heartbeat is now trace.log mtime (host writes one line per sent frame, line-buffered),
#     NOT run_boot.log: host v20 prints [STALL] lines into run_boot.log once per second of stall
#     (that used to be silent) so run_boot.log stays fresh during a stall.
#   - stall threshold 25s x 2 loops -> 8s x 2 loops (loop 3 s): detection ~11-14 s after last frame.
#   - host start stamp guards first 15 s after host launch against a false stall verdict.
#   - on stall: capture_stall_diag saves autoivi thread stacks (debuggerd -b), host/host-tail,
#     trace tail, srvd.log tail, logcat tail to /data/local/dsh/stall_diag_<ts>.txt before rebuild.
#
# 2026-12-29 v19 (cold boot gating):
#   - 冷启动时投屏链路起得太早: 仪表开机动画还没放完, 画面就被投屏页(layer0)盖掉, 而且当时是黑屏,
#     辅助行车 autoivi 还没真正启动好. 现在用 /proc/sys/kernel/random/boot_id 区分"真正的冷启动"
#     与"同一次开机内的看门狗重启": boot_id 与 /data/local/dsh/sr_boot_bootid 不同 = 冷启动.
#   - 冷启动流程: boot_completed -> 等 20 s -> 等 com.dji.autoivi 启动成功
#     (进程存在 + AutoStateService 服务记录存在, 连续 2 次就绪, 最长等 240 s) -> 再多等 30 s
#     (用户要求的冷启动额外延迟) -> 补足 v18 提速省下的时间, 使 boot_completed 后总等待达到
#     COLD_BOOT_TOTAL(110 s) 才开始起投屏链路.
#     (v18 之前冷启动 boot_completed -> 首帧 ~98 s; 现 110 s + 管线 ~20 s ≈ 130 s, 比原来晚 ~30 s.)
#   - 主循环里每次要 start_pipeline 前也先确认 autoivi 已就绪(autoivi_ready), 避免投屏链路
#     先起完而辅助行车还没起来 (最长等 120 s, 超时打 WARN 照常启动, 不卡死).
#
# 2026-12-30 v20 (sleep/wake gate):
#   - 12-30 12:05 复现: 熄火车机只是 suspend (boot_id 不变 -> v19 cold_boot 闸门不触发),
#     休眠 48 分钟后唤醒, 看门狗从休眠前循环中途继续跑, 立即起 q100_host / 给刚起来的 autoivi
#     挂 hooks; 同时旧 dsh_boot_autostart 残留进程(改名 .rc.disabled 仍被 Android 9 init 解析)
#     唤醒后自己点分屏+辅助行车, 把 AutoActivity 拉到主屏分屏里 -> SrVd 虚拟屏收不到帧
#     (host 0 frames) -> autoivi 又发 AUTO_PARKING_OUT -> park handover, 仪表始终没有 SR.
#   - v20: watchdog 主循环维护 TICK_FILE, 每次迭代写 date +%s. 若循环间隔 > SLEEP_GAP_THRESH
#     说明系统休眠/挂起过 -> wake gate: 清旧 park/relayout 标志, 停掉残留 host/SrVd, 等
#     autoivi 就绪 -> start_pipeline 重建整条管线 (不用休眠前的旧虚拟屏/半截状态硬撑).
#     长耗时操作(wait_autoivi_ready / apply_autoivi_hooks / relayout / stall diag)结束会刷新
#     TICK_FILE, 避免被误判为休眠唤醒.
export PATH=/sbin:/system/sbin:/system/bin:/system/xbin
LOG=/data/local/dsh/sr_boot.log
mkdir -p /data/local/dsh
chmod 777 /data/local/dsh 2>/dev/null
log() { echo "$(date '+%Y-%m-%d %H:%M:%S') $*" >> "$LOG"; }

FRIDA=/data/local/tmp/frida-lingfans
HOST_DIR=/data/local/tmp/net_test/xg10
FRIDA_OUT=/data/local/tmp/_frida_run.out
TRACE_LOG=$HOST_DIR/trace.log
HOST_STAMP=$HOST_DIR/host_start.stamp

PARK_REQ=/data/local/dsh/park_req
PARK_MODE=/data/local/dsh/park_mode
PARK_EXIT=/data/local/dsh/park_exit
RELAYOUT=/data/local/dsh/relayout

# v19 cold-boot gate constants
BOOT_ID_FILE=/data/local/dsh/sr_boot_bootid
COLD_BOOT_EXTRA=30     # 用户要求: 冷启动额外延迟 30 s
COLD_BOOT_TOTAL=110    # boot_completed 后到 start_pipeline 的总等待(秒):
                       #   20 s 原有等待 + 30 s 额外延迟 + 60 s 抵消 v18 管线提速(原 ~78 s -> 现 ~18 s)
COLD_BOOT_AUTIVI_TMO=240   # 冷启动等 autoivi 启动成功的最长时间(秒)

# v20 sleep/wake gate
TICK_FILE=/data/local/dsh/sr_boot_tick
SLEEP_GAP_THRESH=25        # 主循环间隔超过这个秒数 = 系统休眠唤醒(正常一轮 3-10 s)

has_srvd()    { ps -ef | grep -q '[S]rVd --w 1024'; }
has_host()    { ps -ef | grep -q '[q]100_host --srfull'; }
guard_alive() { ps -ef | grep -q '[a]utoivi_guard.compiled.js'; }
mms_guard_alive() { ps -ef | grep -q '[m]ms_guard.compiled.js'; }
autoivi_win() { dumpsys window windows 2>/dev/null | grep -q 'com.dji.autoivi/com.dji.autoivi.ui.AutoActivity}'; }
split_active() { dumpsys window windows 2>/dev/null | grep -q 'com.sgmw.lingos.splitscreen'; }

# v19: autoivi 启动成功判据 = 进程存在 + 核心常驻服务 AutoStateService 已在 ActivityManager 中登记
autoivi_ready() {
  [ -n "$(pidof com.dji.autoivi)" ] || return 1
  dumpsys activity services com.dji.autoivi 2>/dev/null | grep -q 'com.dji.autoivi/.service.AutoStateService'
}

# v19: 等 com.dji.autoivi 启动成功(连续两次就绪, 间隔 2 s, 防抖). $1=超时秒数(默认120)
wait_autoivi_ready() {
  _max=${1:-120}
  _t=0
  while [ $_t -lt $_max ]; do
    if autoivi_ready; then
      sleep 2
      if autoivi_ready; then
        return 0
      fi
    fi
    sleep 2
    _t=$((_t+2))
  done
  return 1
}

# v18: run a frida script and return as soon as $3 (success pattern) shows up in its output.
# $1=pid $2=script $3=pattern $4=max seconds.  Output is appended to $LOG (as before).
frida_run_early() {
  _pid=$1; _js=$2; _pat=$3; _tmo=$4
  : > $FRIDA_OUT
  $FRIDA -p $_pid -s $_js > $FRIDA_OUT 2>&1 &
  _fp=$!
  _i=0; _lim=$((_tmo * 4))
  while [ $_i -lt $_lim ]; do
    if grep -q "$_pat" $FRIDA_OUT 2>/dev/null; then
      sleep 0.4
      break
    fi
    kill -0 $_fp 2>/dev/null || break
    sleep 0.25
    _i=$((_i+1))
  done
  kill $_fp 2>/dev/null
  wait $_fp 2>/dev/null
  cat $FRIDA_OUT >> "$LOG"
  if grep -q "$_pat" $FRIDA_OUT 2>/dev/null; then
    rm -f $FRIDA_OUT
    return 0
  fi
  rm -f $FRIDA_OUT
  return 1
}

# v18: snapshot everything useful while the stall is still happening (before killing anything):
# autoivi thread stacks (debuggerd -b), host/run_boot/trace tails, srvd tail, logcat tail.
capture_stall_diag() {
  DIAG=/data/local/dsh/stall_diag_$(date +%m%d_%H%M%S).txt
  APID=$(pidof com.dji.autoivi)
  {
    echo "== SR stall diag $(date '+%Y-%m-%d %H:%M:%S') uptime=$(cut -d' ' -f1 /proc/uptime) =="
    echo "-- ps:"
    ps -ef | grep -E 'q100_host|SrVd|autoivi|dsh_sr_boot' | grep -v grep
    echo "-- trace.log tail:"; tail -22 $TRACE_LOG
    echo "-- run_boot.log tail:"; tail -30 $HOST_DIR/run_boot.log
    echo "-- srvd.log tail:"; tail -15 /data/local/tmp/srvd.log
    echo "-- autoivi stacks (debuggerd -b $APID):"
    [ -n "$APID" ] && timeout 12 debuggerd -b $APID 2>&1 | head -250
    echo "-- logcat tail:"; logcat -d -t 250 2>/dev/null | tail -80
  } >> "$DIAG" 2>&1
  log "stall diag saved: $DIAG"
  ls -t /data/local/dsh/stall_diag_*.txt 2>/dev/null | tail -n +6 | while read f; do rm -f "$f"; done
}

start_pipeline() {
  log "pipeline start: kill autoivi + host, start SrVd"
  kill $(pidof com.dji.autoivi) 2>/dev/null
  kill $(pidof q100_host) 2>/dev/null
  sleep 2
  cd /data/local/tmp
  (nohup app_process -Djava.class.path=/data/local/tmp/srvd.dex /system/bin SrVd --w 1024 --h 384 --dpi 160 --port 9998 --fps 40 > /data/local/tmp/srvd.log 2>&1 < /dev/null &)
  sleep 3
}

apply_autoivi_hooks() {
  PID=$1
  log "apply hooks to autoivi pid=$PID"
  n=0
  while [ $n -lt 40 ]; do
    if dumpsys window windows 2>/dev/null | grep -q 'com.dji.autoivi/com.dji.autoivi.ui.AutoActivity'; then
      break
    fi
    sleep 1
    n=$((n+1))
  done
  log "autoactivity window wait n=$n"
  if [ $n -ge 40 ]; then
    # 2026-12-28 17:53: autoivi crash-restart 后没有 AutoActivity 窗口 (SrVd 不会再 am start)
    # -> 别在无窗口的进程上空转 resize/setres 重试, 直接杀管线让主循环整条重建
    log "no autoactivity window after wait -> kill pipeline for rebuild"
    kill $(pidof q100_host) 2>/dev/null
    kill $(pidof com.dji.autoivi) 2>/dev/null
    SV=$(pgrep -f '[S]rVd --w 1024' | head -1)
    [ -n "$SV" ] && kill $SV
    sleep 2
    return 1
  fi
  sleep 2
  n=0
  ok=""
  while [ $n -lt 8 ]; do
    if frida_run_early $PID /data/local/tmp/resize.compiled.js "geometry fix requestLayout ok" 12; then
      ok=1
      break
    fi
    sleep 2
    n=$((n+1))
  done
  log "resize ok=$ok n=$n"
  # 2026-12-28 18:13: park exit 之后重建的 autoivi 常还落在泊车布局 (resize 日志 before width=538),
  # 而且它自己不会再发 AUTO_DRIVING_IN_APP (退出信号只发给了中途被 kill 的那个进程)。
  # 记下来: guard attach 后由看门狗用 am start 发一次 AUTO_DRIVING_IN_APP 让它切回行车布局。
  WAS_PARK_LAYOUT=""
  if tail -12 "$LOG" | grep -q "before width=538"; then
    WAS_PARK_LAYOUT=1
  fi
  sleep 2
  sr_ok=""
  n=0
  while [ $n -lt 4 ]; do
    if frida_run_early $PID /data/local/tmp/setres.compiled.js "after: 1024x384" 15; then
      sr_ok=1
      break
    fi
    log "setres retry (after not 1024x384) n=$n"
    frida_run_early $PID /data/local/tmp/resize.compiled.js "geometry fix requestLayout ok" 12
    sleep 2
    n=$((n+1))
  done
  log "setres ok=$sr_ok n=$n"
  if [ -z "$sr_ok" ]; then
    log "setres failed -> kill pipeline for full rebuild"
    kill $(pidof q100_host) 2>/dev/null
    kill $(pidof com.dji.autoivi) 2>/dev/null
    SV=$(pgrep -f '[S]rVd --w 1024' | head -1)
    [ -n "$SV" ] && kill $SV
    sleep 2
    return 1
  fi
  sleep 2
  (nohup $FRIDA -p $PID -s /data/local/tmp/autoivi_guard.compiled.js > /data/local/tmp/autoivi_guard.log 2>&1 < /dev/null &)
  sleep 2
  if [ -n "$WAS_PARK_LAYOUT" ]; then
    log "autoivi started in parking layout -> am start AUTO_DRIVING_IN_APP"
    am start -n com.dji.autoivi/com.dji.autoivi.ui.AutoActivity --es mode AUTO_DRIVING_IN_APP >> "$LOG" 2>&1
    sleep 3
    if [ ! -f $RELAYOUT ]; then
      log "relayout flag not touched by guard -> touch it"
      touch $RELAYOUT
    fi
  fi
  return 0
}

# stop the whole SR pipeline (park handover / park exit)
stop_pipeline() {
  kill $(pidof q100_host) 2>/dev/null
  kill $(pidof com.dji.autoivi) 2>/dev/null
  SV=$(pgrep -f '[S]rVd --w 1024' | head -1)
  [ -n "$SV" ] && kill $SV
  sleep 2
}

# park mode: only guard (no resize / no SetResolution) so autoivi shows the OEM parking UI on head-unit
attach_guard_only() {
  log "park mode: attach guard to autoivi pid=$1 (no resize/setres)"
  (nohup $FRIDA -p $1 -s /data/local/tmp/autoivi_guard.compiled.js > /data/local/tmp/autoivi_guard.log 2>&1 < /dev/null &)
  sleep 2
}

# v20: 休眠唤醒门控 —— 熄火后车机多是 suspend 而不是 Android 重启 (boot_id 不变),
# v19 冷启动闸门不会触发. 检测到主循环间隔异常后: 清旧标志, 停掉休眠前残留的 host/SrVd,
# 等 autoivi 就绪, 再 start_pipeline 整条重建 (autoivi 由 SrVd 的 am start --display 77 重新拉起).
wake_from_sleep_gate() {
  _gap=$1
  log "wake from sleep: loop gap ${_gap}s -> wake gate (reset stale pipeline, wait autoivi, rebuild)"
  rm -f $PARK_REQ $PARK_EXIT $PARK_MODE $RELAYOUT
  kill $(pidof q100_host) 2>/dev/null
  SV=$(pgrep -f '[S]rVd --w 1024' | head -1)
  [ -n "$SV" ] && kill $SV
  sleep 1
  if wait_autoivi_ready 60; then
    log "wake gate: autoivi ready pid=$(pidof com.dji.autoivi)"
  else
    log "wake gate: WARN autoivi not ready after 60s -> start SR pipeline anyway"
  fi
  date +%s > "$TICK_FILE"
  start_pipeline
  LAST_PID=""
  STALE_CNT=0
  PARK_ABSENT=0
  date +%s > "$TICK_FILE"
}

# MultiManagerService guard: drop 车机"辅助行车" 分屏请求 (防 system_server split+虚拟屏 崩溃)
attach_mms_guard() {
  MPID=$(pidof com.example.multimanagerservice)
  [ -z "$MPID" ] && return
  log "attach mms_guard to MultiManagerService pid=$MPID"
  (nohup $FRIDA -p $MPID -s /data/local/tmp/mms_guard.compiled.js > /data/local/tmp/mms_guard.log 2>&1 < /dev/null &)
  sleep 1
}

while [ "$(getprop sys.boot_completed)" != "1" ]; do sleep 2; done
BOOT_TS=$(date +%s)
COLD_BOOT=0
BID=$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)
LAST_BID=$(cat $BOOT_ID_FILE 2>/dev/null)
if [ -n "$BID" ] && [ "$BID" != "$LAST_BID" ]; then
  COLD_BOOT=1
  echo "$BID" > $BOOT_ID_FILE
fi
log "boot_completed (cold_boot=$COLD_BOOT); wait 20s"
sleep 20
if [ "$COLD_BOOT" = "1" ]; then
  # v19: 冷启动闸门 -- 必须等辅助行车软件 com.dji.autoivi 启动成功, 再多等 30 s, 才启动投屏链路
  if wait_autoivi_ready $COLD_BOOT_AUTIVI_TMO; then
    log "cold boot: autoivi ready pid=$(pidof com.dji.autoivi) at boot+$(( $(date +%s) - BOOT_TS ))s"
  else
    log "cold boot: WARN autoivi not ready after ${COLD_BOOT_AUTIVI_TMO}s -> continue anyway"
  fi
  log "cold boot: extra settle ${COLD_BOOT_EXTRA}s before SR pipeline"
  sleep $COLD_BOOT_EXTRA
  EL=$(( $(date +%s) - BOOT_TS ))
  if [ $EL -lt $COLD_BOOT_TOTAL ]; then
    GAP=$((COLD_BOOT_TOTAL - EL))
    log "cold boot: compensate v18 pipeline speed-up, wait ${GAP}s more (target boot+${COLD_BOOT_TOTAL}s)"
    sleep $GAP
  fi
  log "cold boot: gate done at boot+$(( $(date +%s) - BOOT_TS ))s -> start SR pipeline"
fi
rm -f $PARK_REQ $PARK_EXIT $PARK_MODE $RELAYOUT

LAST_PID=""
PARK_ABSENT=0
PARK_SINCE=0
STALE_CNT=0
# v20: init tick right before main loop (avoid a false wake-gate on startup)
date +%s > "$TICK_FILE"
while true; do
  # ---- v20: sleep/wake detection ----
  NOW_TS=$(date +%s)
  PREV_TS=$(cat "$TICK_FILE" 2>/dev/null)
  if [ -n "$PREV_TS" ]; then
    LOOP_GAP=$((NOW_TS - PREV_TS))
    if [ "$LOOP_GAP" -gt "$SLEEP_GAP_THRESH" ]; then
      echo "$NOW_TS" > "$TICK_FILE"
      wake_from_sleep_gate "$LOOP_GAP"
      sleep 2
      continue
    fi
  fi
  echo "$NOW_TS" > "$TICK_FILE"

  # ---- keep MultiManagerService guard alive ----
  if ! mms_guard_alive; then
    attach_mms_guard
  fi

  # ---- park handover request from guard ----
  if [ -f $PARK_REQ ]; then
    rm -f $PARK_REQ $RELAYOUT
    touch $PARK_MODE
    chmod 666 $PARK_MODE 2>/dev/null
    log "park handover: stop SR pipeline -> autoivi on head-unit (parking UI)"
    stop_pipeline
    LAST_PID=""
    PARK_ABSENT=0
    PARK_SINCE=$(date +%s)
    continue
  fi

  # ---- park mode: wait for parking UI to end, then rebuild SR pipeline ----
  if [ -f $PARK_MODE ]; then
    if [ -f $PARK_EXIT ]; then
      log "park exit requested -> rebuild SR pipeline"
      rm -f $PARK_EXIT $PARK_REQ $PARK_MODE $RELAYOUT
      stop_pipeline
      LAST_PID=""
      continue
    fi
    PID=$(pidof com.dji.autoivi)
    if [ -n "$PID" ] && [ "$PID" != "$LAST_PID" ]; then
      # 2026-12-28 17:20 test: 泊车模式不再给 autoivi 挂 frida guard
      # (怀疑重启后的 autoivi 被 frida attach 引发 SIGSEGV); park_exit 靠 mms_guard 写
      log "park mode: autoivi pid=$PID up (guard attach SKIPPED - test)"
      LAST_PID=$PID
    fi
    if autoivi_win; then
      PARK_ABSENT=0
    else
      NOW=$(date +%s)
      if [ $((NOW - PARK_SINCE)) -gt 30 ]; then
        PARK_ABSENT=$((PARK_ABSENT+1))
        if [ $PARK_ABSENT -ge 3 ]; then
          log "park mode: AutoActivity window gone -> exit park, rebuild SR pipeline"
          rm -f $PARK_MODE $PARK_EXIT $PARK_REQ $RELAYOUT
          stop_pipeline
          LAST_PID=""
          continue
        fi
      fi
    fi
    sleep 3
    continue
  fi

  # ---- normal SR mode ----
  if ! has_srvd; then
    # v19: 投屏链路启动前先确认辅助行车软件已就绪 (避免链路先起完而 autoivi 还没起来)
    if ! autoivi_ready; then
      log "pipeline start gated: waiting for com.dji.autoivi (pid=$(pidof com.dji.autoivi))"
      if wait_autoivi_ready 120; then
        log "autoivi ready after gate wait: pid=$(pidof com.dji.autoivi)"
      else
        log "WARN: autoivi not ready after 120s -> start pipeline anyway"
      fi
    fi
    date +%s > "$TICK_FILE"
    start_pipeline
    LAST_PID=""
    date +%s > "$TICK_FILE"
  fi

  # 2026-12-28 20:50: frame-stall self-heal (v18: heartbeat = trace.log mtime, 8 s x 2 loops @ 3 s).
  #   autoivi 的 Unity/V8 偶尔 fatal 后进程还在但不再出帧 -> SrVd 收不到新帧 (ImageReader 静默)
  #   -> q100_host 卡在 recv 重试 (host v20 每秒打 [STALL] 到 run_boot.log), trace.log 不再追加。
  #   判据: trace.log mtime 超过 8 s 没更新, 连续 2 次循环都成立 -> 抓现场 + 整条重建。
  #   保护: host 启动后 15 s 内不判 (HOST_STAMP); relayout 进行中不判 ($RELAYOUT 存在)。
  if has_srvd && has_host && [ ! -f $RELAYOUT ]; then
    if [ -f "$TRACE_LOG" ] && [ -f "$HOST_STAMP" ]; then
      MT=$(stat -c %Y "$TRACE_LOG" 2>/dev/null)
      HS=$(stat -c %Y "$HOST_STAMP" 2>/dev/null)
      NOWS=$(date +%s)
      if [ -n "$MT" ] && [ -n "$HS" ] && [ $((NOWS - HS)) -gt 15 ]; then
        if [ $((NOWS - MT)) -gt 8 ]; then
          STALE_CNT=$((STALE_CNT+1))
          if [ $STALE_CNT -ge 2 ]; then
            log "frame stall: trace.log stale $((NOWS - MT))s (host up $((NOWS - HS))s) -> diag + rebuild pipeline"
            capture_stall_diag
            date +%s > "$TICK_FILE"
            stop_pipeline
            LAST_PID=""
            STALE_CNT=0
            sleep 2
            date +%s > "$TICK_FILE"
            continue
          fi
        else
          STALE_CNT=0
        fi
      fi
    fi
  else
    STALE_CNT=0
  fi

  # 2026-12-28 14:20: layout-drift self-heal.
  if has_srvd; then
    WIN=$(dumpsys window windows 2>/dev/null | grep -A20 'com.dji.autoivi/com.dji.autoivi.ui.AutoActivity}' | grep -m1 'Requested w=')
    case "$WIN" in
      *"w=1024 h=384"*) : ;;
      *"w="*)
        if split_active; then
          log "window drift while split-screen active -> skip kill (avoid system_server crash): $WIN"
          sleep 2
          continue
        fi
        log "window drift: $WIN -> rebuild pipeline"
        kill $(pidof q100_host) 2>/dev/null
        kill $(pidof com.dji.autoivi) 2>/dev/null
        SV=$(pgrep -f '[S]rVd --w 1024' | head -1)
        [ -n "$SV" ] && kill $SV
        sleep 3
        continue
        ;;
    esac
  fi

  # 2026-12-28 17:50: guard allowed an AUTO_DRIVING_IN_APP layout switch (switch back to
  # 辅助行车 after park). The layout comes back full width (1024x384) -> redo resize + setres.
  if [ -f $RELAYOUT ]; then
    rm -f $RELAYOUT
    PID=$(pidof com.dji.autoivi)
    if [ -n "$PID" ]; then
      log "relayout requested -> resize + setres pid=$PID"
      n=0; ok=""
      while [ $n -lt 8 ]; do
        if frida_run_early $PID /data/local/tmp/resize.compiled.js "geometry fix requestLayout ok" 12; then
          ok=1
          break
        fi
        sleep 2
        n=$((n+1))
      done
      sleep 2
      n=0; sr_ok=""
      while [ $n -lt 4 ]; do
        if frida_run_early $PID /data/local/tmp/setres.compiled.js "after: 1024x384" 15; then
          sr_ok=1
          break
        fi
        sleep 2
        n=$((n+1))
      done
      log "relayout done resize=$ok setres=$sr_ok"
      sleep 2
      date +%s > "$TICK_FILE"
      continue
    fi
  fi

  PID=$(pidof com.dji.autoivi)
  if [ -n "$PID" ] && [ "$PID" != "$LAST_PID" ]; then
    if guard_alive; then
      log "guard already attached (pid $PID), skip hooks"
    else
      apply_autoivi_hooks "$PID"
      _hook_rc=$?
      date +%s > "$TICK_FILE"
      if [ $_hook_rc -ne 0 ]; then
        log "apply hooks failed -> pipeline killed for rebuild"
        LAST_PID=""
        continue
      fi
    fi
    LAST_PID=$PID
  elif [ -n "$PID" ] && [ "$PID" = "$LAST_PID" ] && ! guard_alive; then
    log "guard missing -> reattach"
    (nohup $FRIDA -p $PID -s /data/local/tmp/autoivi_guard.compiled.js > /data/local/tmp/autoivi_guard.log 2>&1 < /dev/null &)
    sleep 2
  fi

  if ! has_host; then
    log "start q100_host"
    cd $HOST_DIR
    touch $HOST_STAMP
    (nohup timeout 3600 ./q100_host --srfull --sf-native --srvd 127.0.0.1:9998 --fps 30 --quality 50 --enc-thread --trace /data/local/tmp/net_test/xg10/trace.log --save boot_first.jpg --seconds 3600 > run_boot.log 2>&1 < /dev/null &)
    sleep 2
  fi

  sleep 3
done