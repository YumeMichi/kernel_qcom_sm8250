// SPDX-License-Identifier: GPL-2.0-only
/*
 * Xiaomi thermal message device
 *
 * mi_thermald and the thermal profile settings talk to the kernel through
 * /sys/class/thermal/thermal_message. The msm-4.19 kernel had it in the thermal
 * core, which is part of the GKI image now, so provide it from a module.
 */

#define pr_fmt(fmt) "mi_thermal_message: " fmt

#include <linux/cpufreq.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>
#include <drm/drm_panel.h>
#include <linux/soc/qcom/panel_event_notifier.h>

#define MI_THERMAL_BUF_LEN	128
#define MI_THERMAL_PANEL_RETRY	msecs_to_jiffies(1000)
#define MI_THERMAL_PANEL_TRIES	120

struct mi_thermal_cpu_limit {
	struct freq_qos_request req;
	bool active;
};

struct mi_thermal_message {
	struct device *dev;
	struct device_node *np;
	struct mutex lock;	/* protects the strings and the CPU limits */
	struct delayed_work panel_work;
	void *panel_cookie;
	int panel_tries;
	int screen_state;
	int sconfig;
	int temp_state;
	const char *board_sensor;
	const char *ambient_sensor;
	char boost[MI_THERMAL_BUF_LEN];
	char board_sensor_temp[MI_THERMAL_BUF_LEN];
	char ambient_sensor_temp[MI_THERMAL_BUF_LEN];
	struct mi_thermal_cpu_limit limits[NR_CPUS];
};

#define MI_THERMAL_INT_ATTR(_name)						\
static ssize_t _name##_show(struct device *dev,					\
		struct device_attribute *attr, char *buf)			\
{										\
	struct mi_thermal_message *mtm = dev_get_drvdata(dev);			\
										\
	return sysfs_emit(buf, "%d\n", READ_ONCE(mtm->_name));			\
}										\
static ssize_t _name##_store(struct device *dev,				\
		struct device_attribute *attr, const char *buf, size_t len)	\
{										\
	struct mi_thermal_message *mtm = dev_get_drvdata(dev);			\
	int val, ret;								\
										\
	ret = kstrtoint(buf, 10, &val);						\
	if (ret)								\
		return ret;							\
										\
	WRITE_ONCE(mtm->_name, val);						\
	return len;								\
}										\
static DEVICE_ATTR_RW(_name)

#define MI_THERMAL_STR_ATTR(_name)						\
static ssize_t _name##_show(struct device *dev,					\
		struct device_attribute *attr, char *buf)			\
{										\
	struct mi_thermal_message *mtm = dev_get_drvdata(dev);			\
	ssize_t ret;								\
										\
	mutex_lock(&mtm->lock);							\
	ret = sysfs_emit(buf, "%s", mtm->_name);				\
	mutex_unlock(&mtm->lock);						\
	return ret;								\
}										\
static ssize_t _name##_store(struct device *dev,				\
		struct device_attribute *attr, const char *buf, size_t len)	\
{										\
	struct mi_thermal_message *mtm = dev_get_drvdata(dev);			\
										\
	mutex_lock(&mtm->lock);							\
	strscpy(mtm->_name, buf, sizeof(mtm->_name));				\
	mutex_unlock(&mtm->lock);						\
	return len;								\
}										\
static DEVICE_ATTR_RW(_name)

#define MI_THERMAL_NAME_ATTR(_name)						\
static ssize_t _name##_show(struct device *dev,					\
		struct device_attribute *attr, char *buf)			\
{										\
	struct mi_thermal_message *mtm = dev_get_drvdata(dev);			\
										\
	return sysfs_emit(buf, "%s", mtm->_name);				\
}										\
static DEVICE_ATTR_RO(_name)

MI_THERMAL_INT_ATTR(sconfig);
MI_THERMAL_INT_ATTR(temp_state);
MI_THERMAL_STR_ATTR(boost);
MI_THERMAL_STR_ATTR(board_sensor_temp);
MI_THERMAL_STR_ATTR(ambient_sensor_temp);
MI_THERMAL_NAME_ATTR(board_sensor);
MI_THERMAL_NAME_ATTR(ambient_sensor);

static ssize_t screen_state_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct mi_thermal_message *mtm = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(mtm->screen_state));
}
static DEVICE_ATTR_RO(screen_state);

static int mi_thermal_set_cpu_limit(struct mi_thermal_message *mtm,
		unsigned int cpu, unsigned int max)
{
	struct mi_thermal_cpu_limit *limit;
	struct cpufreq_policy *policy;
	int ret;

	if (cpu >= nr_cpu_ids)
		return -EINVAL;

	policy = cpufreq_cpu_get(cpu);
	if (!policy)
		return -ENODEV;

	/* Never pin a cluster below its lowest frequency */
	max = max(max, policy->cpuinfo.min_freq);

	mutex_lock(&mtm->lock);
	limit = &mtm->limits[policy->cpu];
	if (limit->active) {
		ret = freq_qos_update_request(&limit->req, max);
	} else {
		ret = freq_qos_add_request(&policy->constraints, &limit->req,
					   FREQ_QOS_MAX, max);
		limit->active = ret >= 0;
	}
	mutex_unlock(&mtm->lock);

	cpufreq_cpu_put(policy);
	return ret < 0 ? ret : 0;
}

static ssize_t cpu_limits_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	return 0;
}

static ssize_t cpu_limits_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct mi_thermal_message *mtm = dev_get_drvdata(dev);
	unsigned int cpu, max;
	int ret;

	if (sscanf(buf, "cpu%u %u", &cpu, &max) != 2)
		return -EINVAL;

	ret = mi_thermal_set_cpu_limit(mtm, cpu, min_t(unsigned int, max, INT_MAX));
	return ret ? ret : len;
}
static DEVICE_ATTR_RW(cpu_limits);

static struct attribute *mi_thermal_message_attrs[] = {
	&dev_attr_screen_state.attr,
	&dev_attr_sconfig.attr,
	&dev_attr_boost.attr,
	&dev_attr_temp_state.attr,
	&dev_attr_cpu_limits.attr,
	&dev_attr_board_sensor.attr,
	&dev_attr_board_sensor_temp.attr,
	&dev_attr_ambient_sensor.attr,
	&dev_attr_ambient_sensor_temp.attr,
	NULL
};
ATTRIBUTE_GROUPS(mi_thermal_message);

static void mi_thermal_panel_event(enum panel_event_notifier_tag tag,
		struct panel_event_notification *notification, void *data)
{
	struct mi_thermal_message *mtm = data;
	int state;

	if (!notification || notification->notif_data.early_trigger)
		return;

	switch (notification->notif_type) {
	case DRM_PANEL_EVENT_UNBLANK:
		state = 1;
		break;
	case DRM_PANEL_EVENT_BLANK:
	case DRM_PANEL_EVENT_BLANK_LP:
		state = 0;
		break;
	default:
		return;
	}

	WRITE_ONCE(mtm->screen_state, state);
	sysfs_notify(&mtm->dev->kobj, NULL, "screen_state");
}

/* The display driver registers its panel long after this module loads. */
static void mi_thermal_panel_work(struct work_struct *work)
{
	struct mi_thermal_message *mtm = container_of(to_delayed_work(work),
			struct mi_thermal_message, panel_work);
	int i, count = of_count_phandle_with_args(mtm->np, "panel", NULL);

	for (i = 0; i < count; i++) {
		struct device_node *node = of_parse_phandle(mtm->np, "panel", i);
		struct drm_panel *panel = of_drm_find_panel(node);
		void *cookie;

		of_node_put(node);
		if (IS_ERR(panel))
			continue;

		cookie = panel_event_notifier_register(PANEL_EVENT_NOTIFICATION_PRIMARY,
				PANEL_EVENT_NOTIFIER_CLIENT_THERMAL, panel,
				mi_thermal_panel_event, mtm);
		if (IS_ERR_OR_NULL(cookie))
			pr_err("cannot follow the panel: %ld\n", PTR_ERR(cookie));
		else
			mtm->panel_cookie = cookie;
		return;
	}

	if (count > 0 && ++mtm->panel_tries < MI_THERMAL_PANEL_TRIES)
		schedule_delayed_work(&mtm->panel_work, MI_THERMAL_PANEL_RETRY);
	else
		pr_warn("no panel to follow, screen_state stays at 1\n");
}

static int mi_thermal_stub_get(struct thermal_cooling_device *cdev, unsigned long *state)
{
	*state = 0;
	return 0;
}

static int mi_thermal_stub_set(struct thermal_cooling_device *cdev, unsigned long state)
{
	return 0;
}

static const struct thermal_cooling_device_ops mi_thermal_stub_ops = {
	.get_max_state = mi_thermal_stub_get,
	.get_cur_state = mi_thermal_stub_get,
	.set_cur_state = mi_thermal_stub_set,
};

/* The thermal class is not exported, take it from a short lived cooling device. */
static const struct class *mi_thermal_get_class(void)
{
	struct thermal_cooling_device *cdev;
	const struct class *class;

	cdev = thermal_cooling_device_register("mi-thermal-message", NULL,
					       &mi_thermal_stub_ops);
	if (IS_ERR(cdev))
		return ERR_CAST(cdev);

	class = cdev->device.class;
	thermal_cooling_device_unregister(cdev);
	return class;
}

static int mi_thermal_message_probe(struct platform_device *pdev)
{
	struct mi_thermal_message *mtm;
	const struct class *class;

	mtm = devm_kzalloc(&pdev->dev, sizeof(*mtm), GFP_KERNEL);
	if (!mtm)
		return -ENOMEM;

	mtm->np = pdev->dev.of_node;
	mtm->sconfig = -1;
	mtm->screen_state = 1;
	mutex_init(&mtm->lock);
	INIT_DELAYED_WORK(&mtm->panel_work, mi_thermal_panel_work);

	if (of_property_read_string(mtm->np, "board-sensor", &mtm->board_sensor))
		mtm->board_sensor = "invalid";
	if (of_property_read_string(mtm->np, "ambient-sensor", &mtm->ambient_sensor))
		mtm->ambient_sensor = "invalid";

	class = mi_thermal_get_class();
	if (IS_ERR(class))
		return PTR_ERR(class);

	mtm->dev = device_create_with_groups(class, NULL, MKDEV(0, 0), mtm,
					     mi_thermal_message_groups, "thermal_message");
	if (IS_ERR(mtm->dev))
		return PTR_ERR(mtm->dev);

	platform_set_drvdata(pdev, mtm);
	schedule_delayed_work(&mtm->panel_work, 0);
	return 0;
}

static void mi_thermal_message_remove(struct platform_device *pdev)
{
	struct mi_thermal_message *mtm = platform_get_drvdata(pdev);
	int cpu;

	cancel_delayed_work_sync(&mtm->panel_work);
	panel_event_notifier_unregister(mtm->panel_cookie);
	device_unregister(mtm->dev);

	for_each_possible_cpu(cpu)
		if (mtm->limits[cpu].active)
			freq_qos_remove_request(&mtm->limits[cpu].req);
}

static const struct of_device_id mi_thermal_message_match[] = {
	{ .compatible = "xiaomi,thermal-message" },
	{ }
};
MODULE_DEVICE_TABLE(of, mi_thermal_message_match);

static struct platform_driver mi_thermal_message_driver = {
	.probe = mi_thermal_message_probe,
	.remove = mi_thermal_message_remove,
	.driver = {
		.name = "mi_thermal_message",
		.of_match_table = mi_thermal_message_match,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(mi_thermal_message_driver);

MODULE_DESCRIPTION("Xiaomi thermal message device");
MODULE_LICENSE("GPL");
