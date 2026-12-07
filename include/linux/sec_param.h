#ifndef _SEC_PARAM_H_
#define _SEC_PARAM_H_

enum {
	param_index_wireless_charging_mode = 0,
};

static inline bool sec_set_param(int index, void *value)
{
	return true;
}

static inline bool sec_get_param(int index, void *value)
{
	return true;
}

#endif
