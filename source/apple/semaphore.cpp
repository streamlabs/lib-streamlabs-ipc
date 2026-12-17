#include "semaphore.hpp"

#include <cerrno>

sem_t *os::apple::create_semaphore(const std::string &name, unsigned int initial_count)
{
	sem_t *sem;
	do {
		sem = sem_open(name.c_str(), O_CREAT | O_EXCL, 0644, initial_count);
	} while (sem == SEM_FAILED && errno == EINTR);
	return sem;
}

bool os::apple::wait_for_semaphore(sem_t *sem)
{
	// On Darwin the semaphore handle can be descriptor zero.
	if (sem == SEM_FAILED)
		return false;

	// A signal can wake the thread without granting it a permit.
	while (sem_wait(sem) != 0) {
		if (errno != EINTR)
			return false;
	}
	return true;
}

os::apple::semaphore::semaphore(int32_t initial_count /*= 0*/, int32_t maximum_count /*= UINT32_MAX*/)
{
	if (initial_count > maximum_count) {
		throw std::invalid_argument("initial_count can't be larger than maximum_count");
	} else if (maximum_count == 0) {
		throw std::invalid_argument("maximum_count can't be 0");
	}

	sem = create_semaphore("semaphore", initial_count);
}

os::apple::semaphore::~semaphore()
{
	// if (sem_close(sem) < 0)
	//     throw "Could remove the semaphore.";
}

os::error os::apple::semaphore::signal(uint32_t count /*= 1*/)
{
	if (sem_post(sem) < 0)
		return os::error::Error;

	return os::error::Success;
}

void *os::apple::semaphore::get_waitable()
{
	return (void *)sem;
}
