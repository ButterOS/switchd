#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <linux/input.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <poll.h>
#include <dirent.h>

#include "linked_list.h"

enum action_type {
	EVENT_NONE,
	EVENT_POWER_BUTTON,
	EVENT_RESTART_BUTTON,
	EVENT_SLEEP_BUTTON,
	EVENT_SUSPEND_BUTTON,
	EVENT_LID_CLOSED,
	EVENT_LID_OPENED,
	EVENT_DOCK_ATTACHED,
	EVENT_DOCK_DETACHED,
};

struct action {
	struct linked_list link;
	enum action_type tp;
	char *cmd;
};

static void action_run(struct action *action) {
	pid_t pid = fork();
	if (pid == -1) {
		return;
	}

	if (pid == 0) {
		execl("/bin/sh", "/bin/sh", "-c", action->cmd, NULL);
	}
}

struct switchd {
	struct linked_list actions;
};

static void switchd_run_action(struct switchd *switchd, enum action_type tp) {
	for (struct linked_list *elem = switchd->actions.next; elem != &switchd->actions;
	     elem = elem->next) {
		struct action *action = (struct action *)elem;
		if (action->tp == tp) {
			action_run(action);
		}
	}
}

#define ULONG_BITS (sizeof(unsigned long)*8)

static bool bitset_get(const unsigned long *bits, unsigned i) {
        return (bits[i / ULONG_BITS] >> (i % ULONG_BITS)) & 1UL;
}

static void bitset_put(unsigned long *bits, unsigned i) {
        bits[i / ULONG_BITS] |= (unsigned long) 1 << (i % ULONG_BITS);
}

struct device {
	struct switchd *switchd;
	int fd;
	char *name;
	char *path;
};

static bool device_suitable(int fd) {
	unsigned long types[EV_MAX/ULONG_BITS + 1]= { 0 };

	if (ioctl(fd, EVIOCGBIT(EV_SYN, sizeof types), types) == -1) {
		return false;
	}

	if (bitset_get(types, EV_KEY)) {
		unsigned long keys[KEY_MAX/ULONG_BITS + 1] = { 0 };
		if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys) == -1) {
			return false;
		}

		if (bitset_get(keys, KEY_POWER) ||
				bitset_get(keys, KEY_POWER2) ||
				bitset_get(keys, KEY_SLEEP) ||
				bitset_get(keys, KEY_SUSPEND) ||
				bitset_get(keys, KEY_RESTART)) {
			return true;
		}
	}

	if (bitset_get(types, EV_SW)) {
		unsigned long switches[SW_MAX/ULONG_BITS + 1] = { 0 };
		if (ioctl(fd, EVIOCGBIT(EV_SW, sizeof switches), switches) == -1) {
			return false;
		}

		if (bitset_get(switches, SW_LID) ||
				bitset_get(switches, SW_DOCK)) {
			return true;
		}
	}

	return false;
}

static int device_set_mask(const char *name, int fd) {
	struct input_mask mask;

	unsigned long types[EV_MAX/ULONG_BITS + 1]= { 0 };
	bitset_put(types, EV_KEY);
	bitset_put(types, EV_SW);

        mask.type = EV_SYN;
        mask.codes_size = sizeof(types);
        mask.codes_ptr = (uint64_t)(types);

        if (ioctl(fd, EVIOCSMASK, &mask) == -1) {
        	fprintf(stderr, "Could not set EV_SYN mask on %s\n", name);
        	return -1;
        }
	
	unsigned long keys[KEY_MAX/ULONG_BITS + 1] = { 0 };
        bitset_put(keys, KEY_POWER);
        bitset_put(keys, KEY_POWER2);
        bitset_put(keys, KEY_SLEEP);
        bitset_put(keys, KEY_SUSPEND);
        bitset_put(keys, KEY_RESTART);

        mask.type = EV_KEY;
        mask.codes_size = sizeof(keys);
        mask.codes_ptr = (uint64_t)(keys);

        if (ioctl(fd, EVIOCSMASK, &mask) == -1) {
        	fprintf(stderr, "Could not set EV_KEY mask on %s\n", name);
        	return -1;
        }
	
	unsigned long switches[SW_MAX/ULONG_BITS + 1] = { 0 };
        bitset_put(switches, SW_LID);
        bitset_put(switches, SW_DOCK);

	mask.type = EV_SW;
	mask.codes_size = sizeof(switches);
	mask.codes_ptr = (uint64_t)(switches);

	if (ioctl(fd, EVIOCSMASK, &mask) == -1) {
		fprintf(stderr, "Could not set EV_SW mask on %s\n", name);
		return -1;
	}

	return 0;
}

static int device_read(struct device *dev) {
	struct input_event ev;
	int len = read(dev->fd, &ev, sizeof(ev));
	if ((size_t) len != sizeof(ev)) {
		return -1;
	}

	bool active = ev.value != 0;
	enum action_type tp = EVENT_NONE;
	switch (ev.type) {
	case EV_KEY:
		if (!active) {
			break;
		}
		switch (ev.code) {
			case KEY_POWER:
			case KEY_POWER2:
				tp = EVENT_POWER_BUTTON;
				break;
			case KEY_RESTART:
				tp = EVENT_RESTART_BUTTON;
				break;
			case KEY_SLEEP:
				tp = EVENT_SLEEP_BUTTON;
				break;
			case KEY_SUSPEND:
				tp = EVENT_SUSPEND_BUTTON;
				break;
			default:
				break;
		}
		break;
	case EV_SW:
		switch (ev.code) {
			case SW_LID:
				tp = active ? EVENT_LID_CLOSED : EVENT_LID_OPENED;
				break;
			case SW_DOCK:
				tp = active ? EVENT_DOCK_ATTACHED : EVENT_DOCK_DETACHED;
				break;
			default:
				break;
		}
		break;
	default:
		break;
	}

	if (tp != EVENT_NONE) {
		switchd_run_action(dev->switchd, tp);
	}
	return 0;
}

static struct device *create_device(struct switchd *switchd, const char *path) {
	struct device *dev = calloc(1, sizeof(struct device));
	if (dev == NULL) {
		return NULL;
	}

	dev->switchd = switchd;
	dev->fd = open(path, O_RDWR|O_CLOEXEC|O_NOCTTY);
	if (dev->fd == -1) {
		fprintf(stderr, "Could not open device %s: %s\n", path, strerror(errno));
		goto error;
	}

	if (!device_suitable(dev->fd)) {
		fprintf(stderr, "Device %s not suitable\n", path);
		goto error;
	}

	char name[256];
	if (ioctl(dev->fd, EVIOCGNAME(sizeof name), name) == -1) {
		fprintf(stderr, "Could not get device name of %s: %s\n", path, strerror(errno));
		goto error;
	}

	dev->name = strdup(name);
	dev->path = strdup(path);
	if (dev->name == NULL || dev->path == NULL) {
		goto error_setup;
	}

	if (device_set_mask(dev->name, dev->fd) == -1) {
		goto error_setup;
	}

	return dev;
error_setup:
	free(dev->name);
	free(dev->path);
error:
	free(dev);
	return NULL;
}

int main(int argc, char **argv) {
	(void)argc;
	(void)argv;

	struct switchd switchd;
	linked_list_init(&switchd.actions);
	
	for (int i = 1; i < argc - 1; i+=2) {
		struct action *action = calloc(1, sizeof(struct action));
		char *typestr = argv[i];
		if (strcmp(typestr, "power_button") == 0) {
			action->tp = EVENT_POWER_BUTTON;
		} else if (strcmp(typestr, "restart_button") == 0) {
			action->tp = EVENT_RESTART_BUTTON;
		} else if (strcmp(typestr, "sleep_button") == 0) {
			action->tp = EVENT_SLEEP_BUTTON;
		} else if (strcmp(typestr, "suspend_button") == 0) {
			action->tp = EVENT_SUSPEND_BUTTON;
		} else if (strcmp(typestr, "lid_closed") == 0) {
			action->tp = EVENT_LID_CLOSED;
		} else if (strcmp(typestr, "lid_opened") == 0) {
			action->tp = EVENT_LID_OPENED;
		} else if (strcmp(typestr, "dock_attached") == 0) {
			action->tp = EVENT_DOCK_ATTACHED;
		} else if (strcmp(typestr, "dock_detached") == 0) {
			action->tp = EVENT_DOCK_DETACHED;
		} else {
			fprintf(stderr, "Unknown event type: %s\n", typestr);
			return 1;
		}

		action->cmd = argv[i+1];
		linked_list_insert(&switchd.actions, &action->link);
	}

	DIR *directory = opendir("/dev/input/");
	if (directory == NULL) {
		fprintf(stderr, "Could not list /dev/input\n");
		return 1;
	}
	
	struct device **devices = NULL;
	int devicecount = 0;
	struct dirent *entry = NULL;
	while ((entry = readdir(directory)) != NULL) {
		char name[267];
		sprintf(name, "/dev/input/%s", entry->d_name);
		name[255] = '\0';
		
		struct device *dev = create_device(&switchd, name);
		if (dev == NULL) {
			continue;
		}

		devices = realloc(devices, (devicecount + 1) * sizeof(struct device));
		if (devices == NULL) {
			fprintf(stderr, "Allocation failed\n");
			return 1;
		}
		devices[devicecount++] = dev;
	}

	if (devicecount == 0) {
		fprintf(stderr, "No applicable devices\n");
		return 1;
	}

	fprintf(stderr, "Listening to %d event devices\n", devicecount);

	struct pollfd *pfds = calloc(devicecount, sizeof(struct pollfd));
	
	for (int idx = 0; idx < devicecount; idx++) {
		pfds[idx].fd = devices[idx]->fd;
		pfds[idx].events = POLLIN;
	}

	while (true) {
		if (poll(pfds, devicecount, -1) == -1) {
			if (errno == EINTR || errno == EAGAIN) {
				continue;
			}
			fprintf(stderr, "Could not poll: %s\n", strerror(errno));
			return 1;
		}

		for (int idx; idx < devicecount; idx++) {
			struct pollfd *pfd = &pfds[idx];
			if (pfd->revents & (POLLERR | POLLHUP)) {
				fprintf(stderr, "Device died, exiting\n");
				return 0;
			}
			if (pfd->revents & POLLIN) {
				device_read(devices[idx]);
			}
		}
	}
	return 0;
}
