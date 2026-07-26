#!/usr/bin/env bash
set -euo pipefail

usage() {
	printf 'usage: %s [--changed | --all]\n' "$0" >&2
}

mode=changed
if (($# > 1)); then
	usage
	exit 2
fi
if (($# == 1)); then
	case "$1" in
		--changed) mode=changed ;;
		--all) mode=all ;;
		*)
			usage
			exit 2
			;;
	esac
fi

repo_root="$(git rev-parse --show-toplevel)"
cd "$repo_root"

declare -a selected=()
declare -A selected_set=()

add_guard() {
	local name="$1"
	if [[ -z "${selected_set[$name]:-}" ]]; then
		selected+=("$name")
		selected_set[$name]=1
	fi
}

add_core_guards() {
	add_guard cmake-source-files
	add_guard component-map
	add_guard api-surface-map
	add_guard global-module-exports
	add_guard module-header-bridge
	add_guard public-api-naming
}

add_code_guards() {
	add_guard no-std-streams
	add_guard empty-catch-rationale
	add_guard catch-all-classification-self-test
	add_guard module-interface-regressions
	add_guard public-api-map-docs
}

add_http_guards() {
	add_guard http-facade-snapshot
	add_guard route-openapi-docs
	add_guard lifecycle-docs
	add_guard cancellation-docs
	add_guard observability-docs
	add_guard extension-points-docs
	add_guard http-response-helper-policy
	add_guard cost-lifetime-docs
}

add_security_guards() {
	add_guard openssl-raii
	add_guard security-boundaries
	add_guard security-boundaries-self-test
	add_guard security-posture-docs
}

add_package_guards() {
	add_guard package-config
	add_guard cmake-preset-build-dir
	add_guard optimized-presets
	add_guard verification-lanes
	add_guard verification-lanes-self-test
	add_guard package-docs
}

add_release_guards() {
	add_guard planning-state
	add_guard release-docs
	add_guard release-skus
	add_guard release-sku-examples
	add_guard release-notes
	add_guard capability-report-docs
}

add_example_guards() {
	add_guard first-contact-public-dialect
	add_guard public-examples
	add_guard quickstart-examples
	add_guard release-sku-examples
}

add_doc_guards() {
	add_guard first-contact-public-dialect
	add_guard public-api-map-docs
	add_guard cost-lifetime-docs
	add_guard package-docs
	add_guard capability-report-docs
	add_guard lifecycle-docs
	add_guard cancellation-docs
	add_guard security-posture-docs
	add_guard route-openapi-docs
	add_guard observability-docs
	add_guard extension-points-docs
	add_guard http-response-helper-policy
	add_guard release-notes
}

add_all_guards() {
	add_core_guards
	add_code_guards
	add_http_guards
	add_security_guards
	add_package_guards
	add_release_guards
	add_example_guards
	add_doc_guards
}

add_core_guards
if [[ "$mode" == all ]]; then
	add_all_guards
else
	mapfile -t changed_files < <(
		{
			git diff --name-only --diff-filter=ACMR HEAD --
			git ls-files --others --exclude-standard
		} | sort -u
	)

	for path in "${changed_files[@]}"; do
		case "$path" in
			src/*|tests/*|examples/*|benchmarks/*|fuzz/*)
				add_code_guards
				;;
		esac
		case "$path" in
			src/net/*|tests/http*|examples/*http*|examples/quickstart/*|docs/http-*|docs/execution-model.md|docs/cost-lifetime-model.md)
				add_http_guards
				;;
		esac
		case "$path" in
			src/crypto*|src/openssl*|src/net/auth*|src/net/cookie_signing*|src/net/csrf*|src/net/http3*|src/net/jwt*|src/net/password_hash*|src/net/security*|tests/*auth*|tests/*crypto*|tests/*security*|docs/*security*|SECURITY.md)
				add_security_guards
				;;
		esac
		case "$path" in
			CMakeLists.txt|CMakePresets.json|cmake/*|tests/*.cmake|scripts/*|docs/component-map.md|docs/api-surface-map.md|docs/package-*|docs/release-*)
				add_package_guards
				;;
		esac
		case "$path" in
			.github/*|CMakePresets.json|docs/release-*|docs/capability-*|docs/component-map.md|docs/api-surface-map.md|todo/*)
				add_release_guards
				;;
		esac
		case "$path" in
			examples/*|README.md|docs/task-path.md)
				add_example_guards
				;;
		esac
		case "$path" in
			docs/*|README.md|CONTRIBUTING.md|SECURITY.md)
				add_doc_guards
				;;
		esac
	done
fi

run_guard() {
	local name="$1"
	printf '==> %s\n' "$name"
	case "$name" in
		api-surface-map) python3 scripts/check-api-surface-map.py ;;
		cancellation-docs) python3 scripts/check-cancellation-docs.py ;;
		capability-report-docs) python3 scripts/check-capability-report-docs.py ;;
		cmake-preset-build-dir) python3 scripts/check-cmake-preset-build-dir.py . ;;
		cmake-source-files) python3 scripts/check-cmake-source-files.py ;;
		catch-all-classification-self-test) python3 scripts/check-empty-catch-rationale.py --self-test ;;
		component-map) python3 scripts/check-component-map.py ;;
		cost-lifetime-docs) python3 scripts/check-cost-lifetime-docs.py ;;
		empty-catch-rationale) python3 scripts/check-empty-catch-rationale.py . ;;
		extension-points-docs) python3 scripts/check-extension-points-docs.py ;;
		first-contact-public-dialect) python3 scripts/check-first-contact-public-dialect.py ;;
		global-module-exports) python3 scripts/check-global-module-exports.py ;;
		http-facade-snapshot) python3 scripts/check-http-facade-snapshot.py ;;
		http-response-helper-policy) python3 scripts/check-http-response-helper-policy.py ;;
		lifecycle-docs) python3 scripts/check-lifecycle-docs.py ;;
		module-header-bridge) python3 scripts/check-module-header-bridge.py ;;
		module-interface-regressions) scripts/check-module-interface-regressions.sh "$repo_root" ;;
		no-std-streams) python3 scripts/check_no_std_streams.py ;;
		observability-docs) python3 scripts/check-observability-docs.py ;;
		openssl-raii) python3 scripts/check-openssl-raii.py ;;
		optimized-presets) scripts/check-optimized-presets.sh "$repo_root" ;;
		package-config) scripts/check-package-config.sh "$repo_root" ;;
		package-docs) python3 scripts/check-package-docs.py ;;
		planning-state) python3 scripts/check-planning-state.py ;;
		public-api-map-docs) python3 scripts/check-public-api-map-docs.py ;;
		public-api-naming) python3 scripts/check-public-api-naming.py ;;
		public-examples) scripts/check-public-examples.sh ;;
		quickstart-examples) scripts/check-quickstart-examples.sh ;;
		release-docs) python3 scripts/check-release-docs.py ;;
		release-notes) python3 scripts/check-release-notes.py ;;
		release-sku-examples) python3 scripts/check-release-sku-examples.py ;;
		release-skus) python3 scripts/check-release-skus.py ;;
		route-openapi-docs) python3 scripts/check-route-openapi-docs.py ;;
		security-boundaries) python3 scripts/check-security-boundaries.py ;;
		security-boundaries-self-test) python3 scripts/check-security-boundaries.py --self-test ;;
		security-posture-docs) python3 scripts/check-security-posture-docs.py ;;
		verification-lanes) python3 scripts/check-verification-lanes.py ;;
		verification-lanes-self-test) python3 scripts/check-verification-lanes.py --self-test ;;
		*)
			printf 'unknown guard: %s\n' "$name" >&2
			exit 2
			;;
	esac
}

printf 'run-guards: mode=%s, checks=%d\n' "$mode" "${#selected[@]}"
for guard in "${selected[@]}"; do
	run_guard "$guard"
done
printf 'run-guards: ok (%d checks)\n' "${#selected[@]}"
