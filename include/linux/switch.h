#ifndef _LINUX_SWITCH_H
#define _LINUX_SWITCH_H

struct switch_dev {
	const char *name;
	struct device *dev;
	int index;
	int state;
};

static inline int switch_dev_register(struct switch_dev *sdev) { return 0; }
static inline void switch_dev_unregister(struct switch_dev *sdev) {}
static inline void switch_set_state(struct switch_dev *sdev, int state)
{
	if (sdev)
		sdev->state = state;
}

#endif
