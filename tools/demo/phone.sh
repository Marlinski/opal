#!/bin/bash
# phone.sh tap "Text" [n] | type "text" | key CODE | shot FILE
P=${OPAL_ADB:?set OPAL_ADB to the phone (adb -s)}
case "$1" in
  tap)
    adb -s $P shell uiautomator dump /sdcard/ui.xml >/dev/null 2>&1
    adb -s $P exec-out cat /sdcard/ui.xml > /tmp/ui_$$.xml
    xy=$(python3 - "$2" "${3:-1}" /tmp/ui_$$.xml <<'PY'
import re,sys
t,n,f=sys.argv[1],int(sys.argv[2]),sys.argv[3]
x=open(f).read()
hits=[]
for m in re.finditer(r'<node [^>]*>',x):
    a=m.group(0)
    tx=re.search(r' text="([^"]*)"',a); cd=re.search(r'content-desc="([^"]*)"',a)
    if (tx and tx.group(1)==t) or (cd and cd.group(1)==t):
        b=re.search(r'bounds="\[(\d+),(\d+)\]\[(\d+),(\d+)\]"',a).groups()
        b=list(map(int,b)); hits.append(((b[0]+b[2])//2,(b[1]+b[3])//2))
print("%d %d"%hits[n-1] if len(hits)>=n else "")
PY
)
    rm -f /tmp/ui_$$.xml
    [ -z "$xy" ] && { echo "not found: $2"; exit 1; }
    adb -s $P shell input tap $xy ;;
  type) adb -s $P shell "input text '$(echo "$2" | sed 's/ /%s/g')'" ;;
  key) adb -s $P shell input keyevent $2 ;;
  shot) adb -s $P exec-out screencap -p > "$2" ;;
esac
