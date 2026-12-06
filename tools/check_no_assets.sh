#!/bin/sh
# Fails if any staged file (or, with --all, any tracked file) is a game asset, generated/decompiled code,
# editor settings or local notes. Used by tools/hooks/pre-commit; run by hand with --all before a push.
if [ "$1" = "--all" ]; then
    files=$(git ls-files)
else
    files=$(git diff --cached --name-only --diff-filter=ACMR)
fi

bad=$(printf '%s\n' "$files" | grep -iE \
    '(^|/)(assets|generated|re|DATA|VIDEO_TS|\.vscode|\.claude)/|(^|/)(CLAUDE|PLAN)\.md$|\.(xbe|xsh|msh|viv|iso|abk|ast|asf|mus|mpc|mpf|xfn|bum|xbx|x)$')

if [ -n "$bad" ]; then
    echo "check_no_assets: refusing, these must never be committed:" >&2
    printf '  %s\n' $bad >&2
    exit 1
fi
exit 0
