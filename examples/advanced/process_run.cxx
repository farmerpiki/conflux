// Process example: explicit boundary between spawning errors and exit status.
//
// Demonstrates run(), SpawnOptions, captured stdout/stderr, extra environment,
// and non-zero process status without exceptions or shell-specific library APIs.
import conflux.process;
import conflux.types;
import std;

static void print_result(
	std::string_view label,
	std::expected<conflux::process::RunResult, std::error_code> const &result) {
	if (!result) {
		std::println("{}: spawn failed: {}", label, result.error().message());
		return;
	}

	std::println("{}: exit={}", label, result->exit_code);
	if (!result->stdout_out.empty()) {
		std::println("stdout:\n{}", result->stdout_out);
	}
	if (!result->stderr_out.empty()) {
		std::println("stderr:\n{}", result->stderr_out);
	}
}

int main() {
	conflux::process::SpawnOptions opts;
	opts.working_dir = "/tmp";
	opts.extra_env = std::vector<std::string>{"CONFLUX_PROCESS_EXAMPLE=from-extra-env"};
	opts.clear_env = false;

	auto ok = conflux::process::run(
		std::filesystem::path{"/bin/sh"},
		std::vector<std::string_view>{
			"-c",
			"printf 'cwd=%s\\n' \"$PWD\"; "
			"printf 'env=%s\\n' \"$CONFLUX_PROCESS_EXAMPLE\"; "
			"printf 'diagnostic on stderr\\n' >&2",
		},
		opts,
		conflux::process::RunLimits{
			.timeout = std::chrono::seconds{2},
			.max_combined_output_bytes = 64UZ * 1024UZ,
		});
	print_result("successful child", ok);

	// Non-zero exit is part of RunResult, not a spawn error.
	auto non_zero = conflux::process::run(
		std::filesystem::path{"/bin/sh"},
		std::vector<std::string_view>{"-c", "printf 'no crash, just status\\n'; exit 7"});
	print_result("non-zero child", non_zero);

	// Missing executable is a spawn/exec boundary error.
	auto missing = conflux::process::run(
		std::filesystem::path{"/definitely/not/a/conflux/example/binary"},
		std::vector<std::string_view>{});
	print_result("missing executable", missing);
}
