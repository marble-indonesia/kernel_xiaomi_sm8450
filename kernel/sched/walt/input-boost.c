// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2013-2015,2017,2019-2021, The Linux Foundation. All rights reserved.
 */

#define pr_fmt(fmt) "input-boost: " fmt

#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/cpufreq.h>
#include <linux/cpu.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/input.h>
#include <linux/time.h>
#include <linux/sysfs.h>
#include <linux/pm_qos.h>
#include <linux/soc/qcom/panel_event_notifier.h>

#include "walt.h"

#define input_boost_attr_rw(_name)		\
static struct kobj_attribute _name##_attr =	\
__ATTR(_name, 0644, show_##_name, store_##_name)

#define show_one(file_name)			\
static ssize_t show_##file_name			\
(struct kobject *kobj, struct kobj_attribute *attr, char *buf)	\
{								\
	return scnprintf(buf, PAGE_SIZE, "%u\n", file_name);	\
}

#define store_one(file_name)					\
static ssize_t store_##file_name				\
(struct kobject *kobj, struct kobj_attribute *attr,		\
const char *buf, size_t count)					\
{								\
								\
	sscanf(buf, "%u", &file_name);				\
	return count;						\
}

struct cpu_sync {
	int		cpu;
	unsigned int	input_boost_min;
	unsigned int	input_boost_freq;
};

static DEFINE_PER_CPU(struct cpu_sync, sync_info);
static struct workqueue_struct *input_boost_wq;

static struct work_struct input_boost_work;
static struct work_struct powerkey_input_boost_work;

/* Only the ordered input workers change this vote. */
static int input_sched_boost;

static struct delayed_work input_boost_rem;
static u64 last_input_time;
#define MIN_INPUT_INTERVAL (150 * USEC_PER_MSEC)

static DEFINE_PER_CPU(struct freq_qos_request, qos_req);

static void boost_adjust_notify(struct cpufreq_policy *policy)
{
	unsigned int cpu = policy->cpu;
	struct cpu_sync *s = &per_cpu(sync_info, cpu);
	unsigned int ib_min = s->input_boost_min;
	struct freq_qos_request *req = &per_cpu(qos_req, cpu);
	int ret;

	pr_debug("CPU%u policy min before boost: %u kHz\n",
			 cpu, policy->min);
	pr_debug("CPU%u boost min: %u kHz\n", cpu, ib_min);

	ret = freq_qos_update_request(req, ib_min);

	if (ret < 0)
		pr_err("Failed to update freq constraint in boost_adjust: %d\n",
								ib_min);

	pr_debug("CPU%u policy min after boost: %u kHz\n", cpu, policy->min);
}

static void update_policy_online(void)
{
	unsigned int i;
	struct cpufreq_policy *policy;
	struct cpumask online_cpus;

	/* Re-evaluate policy to trigger adjust notifier for online CPUs */
	get_online_cpus();
	online_cpus = *cpu_online_mask;
	for_each_cpu(i, &online_cpus) {
		policy = cpufreq_cpu_get(i);
		if (!policy) {
			pr_err("%s: cpufreq policy not found for cpu%d\n",
							__func__, i);
			return;
		}

		cpumask_andnot(&online_cpus, &online_cpus,
						policy->related_cpus);
		boost_adjust_notify(policy);
	}
	put_online_cpus();
}

/*
 * WALT refcounts each mode. A zero request clears all clients, including
 * Power HAL. Release the mode acquired, even if the sysctl has changed.
 */
static void set_input_sched_boost(int mode)
{
	int ret;

	if (mode == input_sched_boost)
		return;

	if (input_sched_boost) {
		ret = sched_set_boost(-input_sched_boost);
		if (ret) {
			pr_err("failed to release mode %d: %d\n",
			       input_sched_boost, ret);
			return;
		}
		input_sched_boost = NO_BOOST;
	}

	if (mode) {
		ret = sched_set_boost(mode);
		if (ret)
			pr_err("failed to acquire mode %d: %d\n", mode, ret);
		else
			input_sched_boost = mode;
	}
}

static void do_input_boost_rem(struct work_struct *work)
{
	unsigned int cpu;

	for_each_possible_cpu(cpu)
		per_cpu(sync_info, cpu).input_boost_min = 0;

	update_policy_online();
	set_input_sched_boost(NO_BOOST);
}

static void apply_input_boost(const unsigned int *freq, int mode,
			      unsigned int duration_ms)
{
	unsigned int cpu;

	for_each_possible_cpu(cpu)
		per_cpu(sync_info, cpu).input_boost_min = READ_ONCE(freq[cpu]);

	update_policy_online();
	set_input_sched_boost(mode);
	mod_delayed_work(input_boost_wq, &input_boost_rem,
			 msecs_to_jiffies(duration_ms));
}

static void do_input_boost(struct work_struct *work)
{
	apply_input_boost(sysctl_input_boost_freq,
			  READ_ONCE(sysctl_sched_boost_on_input),
			  READ_ONCE(sysctl_input_boost_ms));
}

static void do_powerkey_input_boost(struct work_struct *work)
{
	apply_input_boost(sysctl_powerkey_input_boost_freq,
			  READ_ONCE(sysctl_powerkey_sched_boost_on_input),
			  READ_ONCE(sysctl_powerkey_input_boost_ms));
}

static void inputboost_input_event(struct input_handle *handle,
		unsigned int type, unsigned int code, int value)
{
	u64 now;
	int cpu;
	int enabled = 0;

	for_each_possible_cpu(cpu) {
		if (sysctl_input_boost_freq[cpu] > 0) {
			enabled = 1;
			break;
		}
	}
	if (!enabled)
		return;

	now = ktime_to_us(ktime_get());
	if (now - last_input_time < MIN_INPUT_INTERVAL)
		return;

	if (type == EV_KEY && (code == KEY_POWER || code == KEY_WAKEUP)) {
		if (work_pending(&powerkey_input_boost_work))
			return;

		queue_work(input_boost_wq, &powerkey_input_boost_work);
	} else {
		if (work_pending(&input_boost_work) || work_pending(&powerkey_input_boost_work))
			return;

		queue_work(input_boost_wq, &input_boost_work);
	}

	last_input_time = ktime_to_us(ktime_get());
}

static int inputboost_input_connect(struct input_handler *handler,
		struct input_dev *dev, const struct input_device_id *id)
{
	struct input_handle *handle;
	int error;

	handle = kzalloc(sizeof(struct input_handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;

	handle->dev = dev;
	handle->handler = handler;
	handle->name = "cpufreq";

	error = input_register_handle(handle);
	if (error)
		goto err2;

	error = input_open_device(handle);
	if (error)
		goto err1;

	return 0;
err1:
	input_unregister_handle(handle);
err2:
	kfree(handle);
	return error;
}

static void inputboost_input_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

static const struct input_device_id inputboost_ids[] = {
	/* multi-touch touchscreen */
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT |
			INPUT_DEVICE_ID_MATCH_ABSBIT,
		.evbit = { BIT_MASK(EV_ABS) },
		.absbit = { [BIT_WORD(ABS_MT_POSITION_X)] =
			BIT_MASK(ABS_MT_POSITION_X) |
			BIT_MASK(ABS_MT_POSITION_Y)
		},
	},
	/* touchpad */
	{
		.flags = INPUT_DEVICE_ID_MATCH_KEYBIT |
			INPUT_DEVICE_ID_MATCH_ABSBIT,
		.keybit = { [BIT_WORD(BTN_TOUCH)] = BIT_MASK(BTN_TOUCH) },
		.absbit = { [BIT_WORD(ABS_X)] =
			BIT_MASK(ABS_X) | BIT_MASK(ABS_Y)
		},
	},
	/* Keypad */
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT,
		.evbit = { BIT_MASK(EV_KEY) },
	},
	{ },
};

static struct input_handler inputboost_input_handler = {
	.event		= inputboost_input_event,
	.connect	= inputboost_input_connect,
	.disconnect	= inputboost_input_disconnect,
	.name		= "input-boost",
	.id_table	= inputboost_ids,
};

static void input_boost_panel_event_notifier_callback(enum panel_event_notifier_tag tag,
			struct panel_event_notification *notification, void *data)
{
	if (!notification) {
		pr_err("%s: Invalid panel notification\n", __func__);
		return;
	}

	pr_debug("%s: panel event received, type: %d\n", __func__, notification->notif_type);
	switch (notification->notif_type) {
		case DRM_PANEL_EVENT_UNBLANK:
			if (!work_pending(&powerkey_input_boost_work))
				queue_work(input_boost_wq, &powerkey_input_boost_work);
			break;
		default:
			pr_debug("%s: ignore panel event: %d\n", __func__, notification->notif_type);
			break;
	}
}

struct kobject *input_boost_kobj;
int input_boost_init(void)
{
	int cpu, ret;
	void *cookie;
	struct cpu_sync *s;
	struct cpufreq_policy *policy;
	struct freq_qos_request *req;

	input_boost_wq = alloc_ordered_workqueue("inputboost_wq", WQ_HIGHPRI);
	if (!input_boost_wq)
		return -EFAULT;

	INIT_WORK(&powerkey_input_boost_work, do_powerkey_input_boost);
	INIT_WORK(&input_boost_work, do_input_boost);
	INIT_DELAYED_WORK(&input_boost_rem, do_input_boost_rem);

	for_each_possible_cpu(cpu) {
		s = &per_cpu(sync_info, cpu);
		s->cpu = cpu;
		req = &per_cpu(qos_req, cpu);
		policy = cpufreq_cpu_get(cpu);
		if (!policy) {
			pr_err("%s: cpufreq policy not found for cpu%d\n",
							__func__, cpu);
			return -ESRCH;
		}

		ret = freq_qos_add_request(&policy->constraints, req,
						FREQ_QOS_MIN, policy->min);
		if (ret < 0) {
			pr_err("%s: Failed to add freq constraint (%d)\n",
							__func__, ret);
			return ret;
		}
	}

	ret = input_register_handler(&inputboost_input_handler);
	if (ret < 0) {
		pr_err("%s: Failed to register input handler\n", __func__);
		return ret;
	}

	cookie = panel_event_notifier_register(
			PANEL_EVENT_NOTIFICATION_PRIMARY, PANEL_EVENT_NOTIFIER_CLIENT_CPU_BOOST,
			NULL /* active_panel */, input_boost_panel_event_notifier_callback, NULL);
	if (!cookie)
		pr_err("%s: Failed to register panel notifier\n", __func__);

	return 0;
}
