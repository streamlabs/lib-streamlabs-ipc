#include "ipc-socket-osx.hpp"
#include "ipc.hpp"

#include <algorithm>
#include <errno.h>
#include <fcntl.h>

static int open_fifo(const std::string &path, int flags)
{
	int fd;
	do {
		fd = open(path.c_str(), flags);
	} while (fd < 0 && errno == EINTR);
	return fd;
}

std::unique_ptr<os::apple::socket_osx> os::apple::socket_osx::create(os::create_only_t, const std::string &name)
{
	return std::make_unique<os::apple::socket_osx>(os::create_only, name);
}

std::unique_ptr<os::apple::socket_osx> os::apple::socket_osx::create(os::open_only_t, const std::string &name)
{
	return std::make_unique<os::apple::socket_osx>(os::open_only, name);
}

os::apple::socket_osx::socket_osx(os::create_only_t, const std::string name)
{
	this->name_req = name + "-req";
	this->name_rep = name + "-rep";

	remove(name_req.c_str());
	if (mkfifo(name_req.c_str(), S_IRUSR | S_IWUSR) < 0)
		throw std::exception((const std::exception &)"Could not create request pipe");

	remove(name_rep.c_str());
	if (mkfifo(name_rep.c_str(), S_IRUSR | S_IWUSR) < 0)
		throw std::exception((const std::exception &)"Could not create reply pipe");

	created = true;
}

os::apple::socket_osx::socket_osx(os::open_only_t, const std::string name)
{
	this->name_req = name + "-req";
	this->name_rep = name + "-rep";

	connected = true;
}

os::apple::socket_osx::~socket_osx() {}

void os::apple::socket_osx::wake_request_reader()
{
	// A blocking writer would wait forever if the reader already exited.
	// Keep the wakeup queued until join even if the reader has yet to open the FIFO.
	fd_wake = open_fifo(name_req, O_RDWR | O_NONBLOCK);
	if (fd_wake < 0) {
		ipc::log("Failed to open the IPC request FIFO for shutdown.");
		return;
	}

	const ipc::ipc_size_t header = 0;
	ssize_t count;
	do {
		count = ::write(fd_wake, &header, sizeof(header));
	} while (count < 0 && errno == EINTR);
	// A full FIFO already has data to wake the reader.
	if (count < 0 && errno != EAGAIN)
		ipc::log("Failed to wake the IPC request reader.");
}

void os::apple::socket_osx::clean_file_descriptors()
{
	if (fd_wake >= 0) {
		close(fd_wake);
		fd_wake = -1;
	}

	if (fd_read >= 0) {
		close(fd_read);
		fd_read = -1;
	}

	remove(name_req.c_str());
	remove(name_rep.c_str());
}

uint32_t os::apple::socket_osx::read(char *buffer, size_t buffer_length, bool is_header, SocketType t)
{
	// Keep the FIFO open between reads so the payload stays queued after the writer closes.
	if (is_header && fd_read < 0)
		fd_read = open_fifo(t == REQUEST ? name_req : name_rep, O_RDWR);
	if (fd_read < 0)
		return static_cast<uint32_t>(os::error::Error);

	// A short or interrupted header read must never consume payload bytes.
	size_t offset = 0;
	while (offset < buffer_length) {
		const ssize_t count = ::read(fd_read, buffer + offset, buffer_length - offset);
		if (count < 0 && errno == EINTR)
			continue;
		if (count <= 0)
			break;
		offset += static_cast<size_t>(count);
	}

	if (!is_header || offset != buffer_length) {
		close(fd_read);
		fd_read = -1;
	}
	return static_cast<uint32_t>(offset == buffer_length ? os::error::Success : os::error::Error);
}

uint32_t os::apple::socket_osx::write(const char *buffer, size_t buffer_length, SocketType t)
{
	const int fd = open_fifo(t == REQUEST ? name_req : name_rep, O_WRONLY | O_DSYNC);
	if (fd < 0)
		return static_cast<uint32_t>(os::error::Error);

	// A signal can interrupt a write before or after the FIFO accepts part of a chunk.
	constexpr size_t chunk_size = 8 * 1024;
	size_t offset = 0;
	while (offset < buffer_length) {
		const ssize_t count = ::write(fd, buffer + offset, std::min(chunk_size, buffer_length - offset));
		if (count < 0 && errno == EINTR)
			continue;
		if (count <= 0)
			break;
		offset += static_cast<size_t>(count);
	}

	close(fd);
	return static_cast<uint32_t>(offset == buffer_length ? os::error::Success : os::error::Error);
}

bool os::apple::socket_osx::is_created()
{
	return created;
}

bool os::apple::socket_osx::is_connected()
{
	return connected;
}

void os::apple::socket_osx::set_connected(bool is_connected)
{
	connected = is_connected;
}

void os::apple::socket_osx::handle_accept_callback(os::error code, size_t length)
{
	if (code == os::error::Connected || code == os::error::Success) {
		set_connected(true);
	} else {
		set_connected(false);
	}
}

os::error os::apple::socket_osx::accept(std::shared_ptr<os::async_op> &op, os::async_op_cb_t cb)
{
	if (!is_created()) {
		return os::error::Error;
	}

	std::shared_ptr<os::apple::async_request> ar = std::static_pointer_cast<os::apple::async_request>(op);

	if (!ar) {
		ar = std::make_shared<os::apple::async_request>();
		op = std::static_pointer_cast<os::async_op>(ar);
	}

	ar->set_callback(cb);
	ar->set_system_callback(std::bind(&os::apple::socket_osx::handle_accept_callback, this, std::placeholders::_1, std::placeholders::_2));
	ar->set_sem(NULL);
	connected = true;

	os::error ec = os::error::Connected;

	if (ec != os::error::Pending && ec != os::error::Connected) {
		ar->call_callback(ec, 0);
		ar->cancel();

	} else {
		ar->set_valid(true);
		if (ec == os::error::Connected) {
			ar->call_callback(ec, 0);
		}
	}
	return ec;
}
