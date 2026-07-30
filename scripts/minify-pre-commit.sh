#!/usr/bin/env bash
set -euo pipefail

minifier=${CONFLUX_MINIFIER:-}
anchor=src/types_api.cxx

if [[ -z "$minifier" || ! -f "$minifier" ]]; then
	printf 'set CONFLUX_MINIFIER to the minify.py path\n' >&2
	exit 1
fi

mapfile -t files < <(git diff --cached --name-only --diff-filter=ACMR -- '*.cxx')
if ((${#files[@]} == 0)); then
	exit 0
fi

for file in "${files[@]}"; do
	if [[ ! -f "$file" ]]; then
		continue
	fi
	if [[ "$file" == "$anchor" ]]; then
		python3 "$minifier" -i "$file"
	else
		python3 "$minifier" -i "$file" -t "$anchor"
	fi
done

printf 'minified working-tree files; review and stage them explicitly\n'
