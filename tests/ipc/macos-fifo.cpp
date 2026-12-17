#include "apple/ipc-socket-osx.hpp"
#include "ipc.hpp"
#include "waitable.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <semaphore.h>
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
	// Leave SA_RESTART off so the blocked system call can return EINTR.
	struct sigaction action {};
	action.sa_handler = [](int) { interrupted.store(true); };
	sigemptyset(&action.sa_mask);
	check(sigaction(SIGUSR1, &action, nullptr) == 0, "Could not install signal handler");

	sigset_t signals;
	sigemptyset(&signals);
	sigaddset(&signals, SIGUSR1);
	check(pthread_sigmask(SIG_UNBLOCK, &signals, nullptr) == 0, "Could not unblock SIGUSR1");
}

void wait_until_blocked(pthread_t thread)
{
	thread_basic_info_data_t info{};
	do {
		mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
		auto result = thread_info(pthread_mach_thread_np(thread), THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info), &count);
		check(result == KERN_SUCCESS, "Could not inspect IPC thread");
	} while (info.run_state != TH_STATE_WAITING);
}

void interrupt_blocked_thread(pthread_t thread)
{
	interrupted.store(false);
	wait_until_blocked(thread);
	check(pthread_kill(thread, SIGUSR1) == 0, "Could not interrupt IPC thread");
	while (!interrupted.load())
		std::this_thread::yield();
}

void check_interrupted_wait()
{
	struct semaphore_waitable : os::waitable {
		sem_t *sem;
		void *get_waitable() override { return sem; }
	} item;

	// Darwin can return descriptor zero as a valid semaphore when stdin is closed.
	close(STDIN_FILENO);
	const auto name = "/ipc-wait-" + std::to_string(getpid());
	item.sem = sem_open(name.c_str(), O_CREAT | O_EXCL, 0600, 0);
	check(item.sem != SEM_FAILED, "Could not create test semaphore");
	check(sem_unlink(name.c_str()) == 0, "Could not unlink test semaphore");

	const auto waiter = pthread_self();
	std::thread signaler([&] {
		interrupt_blocked_thread(waiter);
		interrupt_blocked_thread(waiter);
		check(sem_post(item.sem) == 0, "Could not post test semaphore");
	});
	check(item.wait() == os::error::Success, "Interrupted semaphore wait failed");
	signaler.join();
	check(sem_trywait(item.sem) == -1 && errno == EAGAIN, "Wait returned without consuming the permit");
	check(sem_close(item.sem) == 0, "Could not close test semaphore");

	item.sem = SEM_FAILED;
	check(item.wait() == os::error::Error, "Invalid semaphore granted a permit");
}

void check_shutdown_wakeup(const std::string &path, bool wake_first)
{
	auto server = socket_osx::create(os::create_only, path);
	if (wake_first)
		server->cancel_request_reader();

	std::vector<char> buffer(header_size, '!');
	std::thread reader([&] {
		const auto result = server->read(buffer.data(), buffer.size(), true, REQUEST);
		check(result == static_cast<uint32_t>(os::error::Error), "Cancelled header read succeeded");
	});
	if (!wake_first) {
		interrupt_blocked_thread(reader.native_handle());
		server->cancel_request_reader();
	}
	reader.join();
	server->clean_file_descriptors();
}

void check_interrupted_reply(socket_osx &client, const std::string &path, size_t prefix)
{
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
		interrupt_blocked_thread(reader);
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

std::vector<char> make_frame(size_t size)
{
	std::vector<char> frame(header_size + size);
	for (size_t i = 0; i < size; ++i)
		frame[header_size + i] = static_cast<char>(i % 251);
	ipc::make_sendable(frame);
	return frame;
}

void check_shutdown_during_payload(const std::string &path, size_t missing)
{
	auto server = socket_osx::create(os::create_only, path);
	constexpr size_t prefix = 32;
	const auto frame = make_frame(prefix + missing);
	const int fd = open((path + "-req").c_str(), O_RDWR | O_NONBLOCK);
	check(fd >= 0, "Could not open request FIFO");
	constexpr size_t sent = header_size + prefix;
	check(write(fd, frame.data(), sent) == static_cast<ssize_t>(sent), "Could not write partial request");

	std::vector<char> buffer(header_size);
	check(server->read(buffer.data(), header_size, true, REQUEST) == success, "Request header read failed");
	check(ipc::read_size(buffer) == prefix + missing, "Unexpected request size");
	close(fd);
	buffer.resize(ipc::read_size(buffer));
	std::atomic<bool> started{false};
	std::thread reader([&] {
		started.store(true);
		const auto result = server->read(buffer.data(), buffer.size(), false, REQUEST);
		check(result == static_cast<uint32_t>(os::error::Error), "Shutdown completed a truncated request");
	});
	while (!started.load())
		std::this_thread::yield();
	wait_until_blocked(reader.native_handle());
	server->cancel_request_reader();
	reader.join();
	check(std::equal(buffer.begin(), buffer.begin() + prefix, frame.begin() + header_size), "Reader did not consume the request prefix");
	server->clean_file_descriptors();
}

enum class InterruptAt { Open, FullPipe, PartialWrite };

void check_interrupted_write(socket_osx &server, const std::string &path, InterruptAt stage, size_t frame_size)
{
	const auto frame = make_frame(frame_size - header_size);
	const auto pipe = path + "-rep";
	int fd = -1;
	size_t padding = 0;
	char block[4096]{};
	if (stage != InterruptAt::Open) {
		fd = open(pipe.c_str(), O_RDWR | O_NONBLOCK);
		check(fd >= 0, "Could not open reply FIFO for prefilling");
		// Fill the FIFO to its actual capacity. For a short write, leave room for just part of the first chunk.
		ssize_t count;
		while ((count = write(fd, block, sizeof(block))) > 0)
			padding += static_cast<size_t>(count);
		check(count < 0 && errno == EAGAIN, "Could not fill reply FIFO");
		if (stage == InterruptAt::PartialWrite) {
			check(read(fd, block, sizeof(block)) == sizeof(block), "Could not make room for a partial write");
			padding -= sizeof(block);
		}
	}

	std::atomic<bool> started{false}, done{false};
	std::thread writer([&] {
		started.store(true);
		check(server.write(frame.data(), frame.size(), REPLY) == success, "Interrupted reply write failed");
		done.store(true);
	});
	while (!started.load())
		std::this_thread::yield();
	interrupt_blocked_thread(writer.native_handle());

	// Delay opening the reader until the writer's open() has been interrupted.
	if (stage == InterruptAt::Open) {
		fd = open(pipe.c_str(), O_RDWR | O_NONBLOCK);
		check(fd >= 0, "Could not open delayed reply reader");
	}

	std::vector<char> received;
	for (;;) {
		const bool finished = done.load();
		const ssize_t count = read(fd, block, sizeof(block));
		if (count > 0) {
			received.insert(received.end(), block, block + count);
			continue;
		}
		check(count < 0 && errno == EAGAIN, "Could not drain reply FIFO");
		if (finished)
			break;
		std::this_thread::yield();
	}
	writer.join();
	close(fd);
	check(received.size() == padding + frame.size(), "Interrupted write lost or duplicated bytes");
	check(std::equal(frame.begin(), frame.end(), received.begin() + padding), "Interrupted write corrupted the reply");
}

void check_frame(socket_osx &sender, socket_osx &receiver, SocketType pipe, size_t size)
{
	const auto frame = make_frame(size);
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
	setup_signal();
	check_interrupted_wait();

	char directory[] = "./ipc-fifo-XXXXXX";
	check(mkdtemp(directory) != nullptr, "Could not create test directory");
	const std::string path = std::string(directory) + "/test";
	check_shutdown_wakeup(path, true);
	check_shutdown_wakeup(path, false);
	constexpr size_t missing_bytes[] = {1, header_size, header_size + 1, 8192};
	for (size_t missing : missing_bytes)
		check_shutdown_during_payload(path, missing);
	auto server = socket_osx::create(os::create_only, path);
	auto client = socket_osx::create(os::open_only, path);
	// Interrupt both an empty FIFO and a header split across two writes.
	check_interrupted_reply(*client, path, 0);
	check_interrupted_reply(*client, path, 3);
	check_interrupted_write(*server, path, InterruptAt::Open, 68);
	check_interrupted_write(*server, path, InterruptAt::FullPipe, 68);
	check_interrupted_write(*server, path, InterruptAt::PartialWrite, 8192);
	check_interrupted_write(*server, path, InterruptAt::PartialWrite, 8193);
	// Exercise exact 8 KiB boundaries with and without the header, and multi-chunk frames.
	for (size_t size : {1, 60, 8183, 8184, 8185, 8192, 16376, 65536}) {
		check_frame(*client, *server, REQUEST, size);
		check_frame(*server, *client, REPLY, size);
	}
	client->clean_file_descriptors();
	server->clean_file_descriptors();
	check(rmdir(directory) == 0, "Could not remove test directory");
}
