#!/usr/bin/env bash
# Claude Code hook: forwards the hook event JSON (stdin) to the status board,
# with a display name for the session in the X-Session-Name header.
# The statusboard plugin's hooks/hooks.json runs it. Extra arguments go to curl (for example retries).
# Env: STATUSBOARD_HOST (default statusboard.local); install.js sets it in settings.json "env".
#
# Name order: /rename title, then Claude's own title, then git repo name, then the folder the session started in.
# The titles come from the transcript file, whose format is not documented; if it changes, the fallbacks take over.

t=$(date +%s%3N)  # event time, taken first so slow lookups below do not change it
board="${STATUSBOARD_HOST:-statusboard.local}"
input=$(cat)

# Prints a top-level string field of the hook JSON, with \\ turned into /.
json_field() {
  printf '%s' "$input" | grep -o "\"$1\":\"[^\"]*\"" | head -1 | sed -e "s/^\"$1\":\"//" -e 's/"$//' -e 's#\\\\#/#g'
}

name=""
if [ "$(json_field hook_event_name)" != "SessionEnd" ]; then
  transcript=$(json_field transcript_path)
  if [ -f "$transcript" ]; then
    name=$(grep -o '"customTitle":"[^"]*"' "$transcript" | tail -1 | cut -d'"' -f4)
    [ -z "$name" ] && name=$(grep -o '"aiTitle":"[^"]*"' "$transcript" | tail -1 | cut -d'"' -f4)
  fi
  if [ -z "$name" ]; then
    dir="${CLAUDE_PROJECT_DIR:-$(json_field cwd)}"
    dir="${dir//\\//}"
    name=$(basename "$(git -C "$dir" rev-parse --show-toplevel 2>/dev/null || printf '%s' "$dir")")
  fi
fi

printf '%s' "$input" | curl -s --connect-timeout 1 -m 3 "$@" \
  -H "Content-Type: application/json" -H "X-Session-Name: $name" \
  -X POST --data-binary @- "http://$board/hook?host=$(hostname)&t=$t" >/dev/null
exit 0
