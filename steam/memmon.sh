#!/bin/bash
# Memory monitor for a Proton game on Mali: system + game CPU (anon) vs GPU (/dev/mali0) memory.
# Usage: memmon.sh <exe-name-pattern> <output.csv> [duration_s]
PAT="${1:?usage: memmon.sh <exe-name-pattern> <output.csv> [duration_s]}"; OUT="${2:-memmon.csv}"; DUR="${3:-3600}"
echo "time,MemAvailable_MiB,Swap_used_MiB,MemFree_MiB,game_RSS_MiB,game_RssAnon_MiB,game_RssShmem_MiB,game_RssFile_MiB,mali0_Rss_MiB" >> "$OUT"
end=$(( $(date +%s) + DUR )); n=0
while [ "$(date +%s)" -lt "$end" ]; do
  p=$(pgrep -af "$PAT" | grep -E '^[0-9]+ S:' | awk '{print $1}' | head -1)
  sys=$(awk '/^MemAvailable/{a=int($2/1024)} /^MemFree/{fr=int($2/1024)} /^SwapTotal/{st=$2} /^SwapFree/{sf=$2} END{print a","int((st-sf)/1024)","fr}' /proc/meminfo)
  if [ -n "$p" ]; then
    st=$(awk '/^VmRSS/{r=int($2/1024)} /^RssAnon/{a=int($2/1024)} /^RssShmem/{s=int($2/1024)} /^RssFile/{f=int($2/1024)} END{print r","a","s","f}' /proc/$p/status 2>/dev/null)
    mali=$(awk '/^[0-9a-f]+-[0-9a-f]+ /{m=($0 ~ /mali0/)} m && /^Rss:/{s+=$2} END{print int(s/1024)}' /proc/$p/smaps 2>/dev/null)
    echo "$(date +%T),$sys,$st,${mali:-0}" >> "$OUT"
    n=$((n+1))
    if [ $((n % 5)) -eq 0 ]; then
      { echo "== $(date +%T) top mappings (Rss MiB)"; awk '/^[0-9a-f]+-[0-9a-f]+ /{nm=$6; if(nm=="")nm="[anon]"} /^Rss:/{r[nm]+=$2} END{for(k in r) printf "%7d %s\n", r[k]/1024, k}' /proc/$p/smaps 2>/dev/null | sort -rn | head -6; } >> "${OUT%.csv}-maps.txt"
    fi
  else
    echo "$(date +%T),$sys,0,0,0,0,0" >> "$OUT"
  fi
  sleep 1
done
