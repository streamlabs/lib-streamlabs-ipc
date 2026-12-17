#include "apple/ipc-socket-osx.hpp"
#include "ipc.hpp"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
using os::apple::socket_osx;
constexpr size_t header_size = sizeof(ipc::ipc_size_t);
constexpr auto success = static_cast<uint32_t>(os::error::Success);

void check(bool ok, const char *message)
{
	if (!ok) {
		std::fprintf(stderr, "%s\n", message);
		std::exit(EXIT_FAILURE);
	}
}

std::atomic<bool> interrupted{false};
static_assert(std::atomic<bool>::is_always_lock_free);

void setup_signal()
{
	// Leave SA_RESTART off so the blocked read returns EINTR.
	struct sigaction action {};
	action.sa_handler = [](int) { interrupted.store(true); };
	sigemptyset(&action.sa_mask);
	check(sigaction(SIGUSR1, &action, nullptr) == 0, "Could not install signal handler");

	sigset_t signals;
	sigemptyset(&signals);
	sigaddset(&signals, SIGUSR1);
	check(pthread_sigmask(SIG_UNBLOCK, &signals, nullptr) == 0, "Could not unblock SIGUSR1");
}

void interrupt_read(pthread_t reader)
{
	// Wait for the reader to block in the kernel before sending the signal.
	thread_basic_info_data_t info{};
	do {
		mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
		auto result = thread_info(pthread_mach_thread_np(reader), THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info), &count);
		check(result == KERN_SUCCESS, "Could not inspect reader thread");
	} while (info.run_state != TH_STATE_WAITING);

	check(pthread_kill(reader, SIGUSR1) == 0, "Could not interrupt reader");
	while (!interrupted.load())
		std::this_thread::yield();
}

void check_interrupted_reply(socket_osx &client, const std::string &path, size_t prefix)
{
	interrupted.store(false);
	constexpr size_t payload_size = 60;
	std::vector<char> frame(header_size + payload_size, 'x');
	std::fill_n(frame.begin(), header_size, 0);
	ipc::make_sendable(frame);
	const auto reader = pthread_self();
	std::thread sender([&] {
		// Opening the writer waits for the client to open its end of the FIFO.
		int fd = open((path + "-rep").c_str(), O_WRONLY);
		check(fd >= 0, "Could not open reply FIFO");
		if (prefix)
			check(write(fd, frame.data(), prefix) == static_cast<ssize_t>(prefix), "Could not write partial header");
		interrupt_read(reader);
		const auto remaining = frame.size() - prefix;
		check(write(fd, frame.data() + prefix, remaining) == static_cast<ssize_t>(remaining), "Could not write reply");
		close(fd);
	});

	// Give an over-read space to land so we can detect it before attempting the payload read.
	std::vector<char> buffer(frame.size(), '!');
	check(client.read(buffer.data(), header_size, true, REPLY) == success, "Interrupted header read failed");
	check(std::equal(buffer.begin(), buffer.begin() + header_size, frame.begin()), "Incorrect reply header");
	sender.join();
	check(std::all_of(buffer.begin() + header_size, buffer.end(), [](char c) { return c == '!'; }), "Header read consumed reply payload");
	check(client.read(buffer.data(), payload_size, false, REPLY) == success, "Reply payload read failed");
	check(std::equal(buffer.begin(), buffer.begin() + payload_size, frame.begin() + header_size), "Incorrect reply payload");
}

void check_frame(socket_osx &sender, socket_osx &receiver, SocketType pipe, size_t size)
{
	std::vector<char> frame(header_size + size);
	for (size_t i = 0; i < size; ++i)
		frame[header_size + i] = static_cast<char>(i % 251);
	ipc::make_sendable(frame);

	std::thread writer([&] { check(sender.write(frame.data(), frame.size(), pipe) == success, "Frame write failed"); });
	std::vector<char> buffer(header_size);
	check(receiver.read(buffer.data(), header_size, true, pipe) == success, "Frame header read failed");
	check(ipc::read_size(buffer) == size, "Incorrect frame length");
	buffer.resize(size);
	check(receiver.read(buffer.data(), size, false, pipe) == success, "Frame payload read failed");
	check(std::equal(buffer.begin(), buffer.end(), frame.begin() + header_size), "Incorrect frame payload");
	writer.join();
}
}

int main()
{
	char directory[] = "./ipc-fifo-XXXXXX";
	check(mkdtemp(directory) != nullptr, "Could not create test directory");
	const std::string path = std::string(directory) + "/test";
	auto server = socket_osx::create(os::create_only, path);
	auto client = socket_osx::create(os::open_only, path);
	setup_signal();
	// Interrupt both an empty FIFO and a header split across two writes.
	check_interrupted_reply(*client, path, 0);
	check_interrupted_reply(*client, path, 3);
	// Exercise exact 8 KiB boundaries with and without the header, and multi-chunk frames.
	for (size_t size : {1, 60, 8183, 8184, 8185, 8192, 16376, 65536}) {
		check_frame(*client, *server, REQUEST, size);
		check_frame(*server, *client, REPLY, size);
	}
	client->clean_file_descriptors();
	server->clean_file_descriptors();
	check(rmdir(directory) == 0, "Could not remove test directory");
}
