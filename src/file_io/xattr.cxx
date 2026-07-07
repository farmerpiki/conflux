module;
#include <liburing.h>

module conflux.file_io.reader;
import std;

namespace conflux::file_io {

root::Task<std::size_t> FileReader::async_fgetxattr(
	FileHandle const &fh,
	std::string name,
	std::span<char> buf) {
	auto [task, src, sqe] = prepare_sqe_direct<std::size_t>();
	if (!sqe) {
		return std::move(task);
	}
	auto name_owner = std::make_unique<std::string>(std::move(name));
	visit_fd(fh, [&](RingFd auto fd) {
		sqe.prep_fgetxattr(fd, name_owner->c_str(), buf.data(), static_cast<unsigned>(buf.size()));
	});
	auto [slot, gen] =
		reserve_bridge_direct<std::size_t>(std::move(src), [name_owner = std::move(name_owner)](IoResult r) mutable {
			return static_cast<std::size_t>(r.res);
		});
	io_uring_sqe_set_data64(sqe.raw(), encode_ud_(slot, gen));
	return std::move(task);
}

root::Task<void> FileReader::async_fsetxattr(
	FileHandle const &fh,
	std::string name,
	std::string data,
	int flags) {
	auto [task, src, sqe] = prepare_sqe_direct<void>();
	if (!sqe) {
		return std::move(task);
	}
	auto kv = std::make_unique<std::pair<std::string, std::string>>(std::move(name), std::move(data));
	visit_fd(fh, [&](RingFd auto fd) {
		sqe.prep_fsetxattr(fd, kv->first.c_str(), kv->second.c_str(), flags, static_cast<unsigned>(kv->second.size()));
	});
	auto [slot, gen] = reserve_bridge_direct<void>(std::move(src), [kv = std::move(kv)](IoResult) mutable {});
	io_uring_sqe_set_data64(sqe.raw(), encode_ud_(slot, gen));
	return std::move(task);
}

root::Task<std::size_t> FileReader::async_getxattr(
	std::string path,
	std::string name,
	std::span<char> buf) {
	auto [task, src, sqe] = prepare_sqe_direct<std::size_t>();
	if (!sqe) {
		return std::move(task);
	}
	auto kp = std::make_unique<std::pair<std::string, std::string>>(std::move(path), std::move(name));
	sqe.prep_getxattr(kp->second.c_str(), buf.data(), kp->first.c_str(), static_cast<unsigned>(buf.size()));
	auto [slot, gen] = reserve_bridge_direct<std::size_t>(std::move(src), [kp = std::move(kp)](IoResult r) mutable {
		return static_cast<std::size_t>(r.res);
	});
	io_uring_sqe_set_data64(sqe.raw(), encode_ud_(slot, gen));
	return std::move(task);
}

root::Task<void> FileReader::async_setxattr(
	std::string path,
	std::string name,
	std::string data,
	int flags) {
	auto [task, src, sqe] = prepare_sqe_direct<void>();
	if (!sqe) {
		return std::move(task);
	}
	struct XattrState {
		std::string path;
		std::string name;
		std::string data;
	};
	auto st = std::make_unique<XattrState>(
		XattrState{.path = std::move(path), .name = std::move(name), .data = std::move(data)});
	sqe.prep_setxattr(
		st->name.c_str(),
		st->data.c_str(),
		st->path.c_str(),
		flags,
		static_cast<unsigned>(st->data.size()));
	auto [slot, gen] = reserve_bridge_direct<void>(std::move(src), [st = std::move(st)](IoResult) mutable {});
	io_uring_sqe_set_data64(sqe.raw(), encode_ud_(slot, gen));
	return std::move(task);
}

} // namespace conflux::file_io
