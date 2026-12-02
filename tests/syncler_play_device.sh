#!/system/bin/sh
# syncler_play_device.sh <clip> <label> <seconds> [capture second]   (on the box, as root; push to /data/local/tmp)
# Plays /sdcard/Movies/fel/<clip> in Syncler's built-in ExoPlayer over a local HTTP server, samples dvfel stats and
# video_composer counters every 15 s, VDIN captures at the capture second, logcat + dmesg. Output: /sdcard/syncler/<label>
CLIP=$1; L=$2; SECS=${3:-60}; CAP=${4:-}
O=/sdcard/syncler/$L; rm -rf $O; mkdir -p $O /data/temp
BB=/data/adb/magisk/busybox
input keyevent KEYCODE_WAKEUP; cmd hdmi_control onetouchplay >/dev/null 2>&1
am force-stop com.syncler; am force-stop org.xbmc.kodi.fel; am force-stop org.videolan.vlc.fel; sleep 2
pkill -f "busybox httpd" 2>/dev/null; $BB httpd -p 127.0.0.1:8090 -h /sdcard/Movies/fel
logcat -G 16M; logcat -c; dmesg -C
echo "play: Syncler $CLIP ($L) for $SECS s"
am start -a android.intent.action.VIEW -d http://127.0.0.1:8090/$CLIP -t video/x-matroska \
  -n com.syncler/com.swordfish.ui.screen.videoplayer.exoPlayer.PlayerActivity >/dev/null
t=0
while [ $t -lt $SECS ]; do
  sleep 1; t=$((t+1))
  if [ -n "$CAP" ] && [ $t -eq $CAP ]; then
    n=0; while [ $n -lt 6 ]; do n=$((n+1)); cd /data/temp; /vendor/bin/screencatch -m -t 1 -p /data/temp 0 0 3840 2160 960 540 >/dev/null 2>&1; mv /data/temp/1.bmp $O/cap$n.bmp; done
    t=$((t+6))
  fi
  if [ $((t % 15)) -eq 0 ]; then
    { echo "== t=$t $(cat /sys/class/display/mode)"; cat /sys/class/video_composer/drop_cnt
      grep -E "^fixes|^el in|^bl paired|^wait checks|^el_margin" /sys/kernel/debug/dvfel/stats; } >> $O/stats.txt
  fi
done
cat /sys/kernel/debug/dvfel/stats > $O/dvfel_end.txt
am force-stop com.syncler; sleep 2
cat /sys/kernel/debug/dvfel/stats > $O/dvfel_stop.txt
pkill -f "busybox httpd"
logcat -d > $O/logcat.txt; dmesg > $O/dmesg.txt
tail -n 8 $O/stats.txt
