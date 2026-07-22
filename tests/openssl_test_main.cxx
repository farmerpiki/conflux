#include <catch2/catch_session.hpp>

#if CONFLUX_HAS_TLS
	#include <openssl/crypto.h>
#endif

import conflux.tests.support;

namespace {

class TestOpenSslProcessCleanup {
public:
	~TestOpenSslProcessCleanup() noexcept {
		conflux::tests::shutdown_test_servers();
#if CONFLUX_HAS_TLS
		OPENSSL_cleanup();
#endif
	}
};

static_assert(sizeof(TestOpenSslProcessCleanup) == 1);

} // namespace

int main(
	int argc,
	char **argv) {
	TestOpenSslProcessCleanup const openssl_process_cleanup;
	int result = 0;
	{
		Catch::Session session;
		result = session.run(argc, argv);
	}
	return result;
}
