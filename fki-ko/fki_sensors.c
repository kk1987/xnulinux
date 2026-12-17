// SPDX-License-Identifier: GPL-2.0-only
/*
 * Host hardware-monitoring sensors for the foreign kernel (fki.h): the temperatures, voltages, currents and fan speeds of
 * Linux's hwmon devices, as /sys/class/hwmon shows them.
 *
 * hwmon has no in-kernel reader API, so its sysfs attributes are read as files: the sensors are found once at module
 * load (hwmonN/{name, tempM_input, inM_input, currM_input, fanM_input} and their _label), and a kworker reads their values into a
 * cache under a spinlock. The _input files stay open from the load: a kernel thread resolves paths from the root it
 * started with, the initramfs's after switch_root, where /sys is an empty directory. A sysfs file read again from
 * offset 0 shows its attribute anew. fki_sensor_read() serves that cache from XNU's atomic upcall context and schedules a refresh
 * when it is older than a second, so the host reads its sensors only while the guest asks for them.
 */
#include "fki.h"
#include "fki_internal.h"
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/limits.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#define FKI_HWMON_DEVICES 32	/* hwmon0..hwmon31 are looked at; the numbers can have gaps */
#define FKI_HWMON_CHANNELS 16	/* channels of one kind per device */

struct fki_sensor_src {
	struct file *input;	/* the _input attribute, opened at load */
	unsigned int kind;
};

static struct fki_sensor_src fki_sensor_srcs[FKI_SENSORS_MAX];
static unsigned int fki_sensor_count;
static DEFINE_SPINLOCK(fki_sensor_lock);
static struct fki_sensor fki_sensor_cache[FKI_SENSORS_MAX];
static unsigned long fki_sensor_jiffies;

/* f's contents from offset 0 without the trailing newline: its length, or a negative errno */
static long fki_sysfs_read_file(struct file *f, char *buf, size_t size)
{
	loff_t pos = 0;
	ssize_t n = kernel_read(f, buf, size - 1, &pos);

	if (n < 0)
		return n;
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == ' '))
		n--;
	buf[n] = 0;
	return n;
}

static long fki_sysfs_read(const char *path, char *buf, size_t size)
{
	struct file *f = filp_open(path, O_RDONLY, 0);
	long n;

	if (IS_ERR(f))
		return PTR_ERR(f);
	n = fki_sysfs_read_file(f, buf, size);
	filp_close(f, NULL);
	return n;
}

static long fki_sysfs_int(struct file *f, int *out)
{
	char buf[24];
	long n = fki_sysfs_read_file(f, buf, sizeof(buf));

	if (n < 0)
		return n;
	return kstrtoint(buf, 10, out);
}

static void fki_sensors_find(void)
{
	static const struct { const char *prefix; unsigned int first, kind; } kinds[] = {
		{ "temp", 1, FKI_SENSOR_TEMP },
		{ "in", 0, FKI_SENSOR_VOLTAGE },
		{ "curr", 1, FKI_SENSOR_CURRENT },
		{ "fan", 1, FKI_SENSOR_FAN },
	};
	char path[64], dev[32], label[24];
	unsigned int h, k, c;
	int v;

	for (h = 0; h < FKI_HWMON_DEVICES; h++) {
		snprintf(path, sizeof(path), "/sys/class/hwmon/hwmon%u/name", h);
		if (fki_sysfs_read(path, dev, sizeof(dev)) < 0)
			continue;
		for (k = 0; k < ARRAY_SIZE(kinds); k++)
			for (c = kinds[k].first; c < kinds[k].first + FKI_HWMON_CHANNELS; c++) {
				struct fki_sensor_src *s = &fki_sensor_srcs[fki_sensor_count];
				struct fki_sensor *e = &fki_sensor_cache[fki_sensor_count];

				struct file *f;

				snprintf(path, sizeof(path), "/sys/class/hwmon/hwmon%u/%s%u_input", h, kinds[k].prefix, c);
				f = filp_open(path, O_RDONLY, 0);
				if (IS_ERR(f))
					continue;
				if (fki_sysfs_int(f, &v) < 0) {
					filp_close(f, NULL);
					continue;
				}
				if (fki_sensor_count == FKI_SENSORS_MAX) {
					pr_warn("fki: more than %d host sensors: hwmon%u/%s%u and later ones left out\n",
						FKI_SENSORS_MAX, h, kinds[k].prefix, c);
					filp_close(f, NULL);
					return;
				}
				s->input = f;
				snprintf(path, sizeof(path), "/sys/class/hwmon/hwmon%u/%s%u_label", h, kinds[k].prefix, c);
				if (fki_sysfs_read(path, label, sizeof(label)) <= 0)
					snprintf(label, sizeof(label), "%s%u", kinds[k].prefix, c);
				s->kind = kinds[k].kind;
				e->kind = kinds[k].kind;
				e->value = v;
				snprintf(e->name, sizeof(e->name), "%s %s", dev, label);
				fki_sensor_count++;
			}
	}
}

static void fki_sensors_work_fn(struct work_struct *work)
{
	int values[FKI_SENSORS_MAX];
	unsigned long flags;
	unsigned int i;

	(void)work;
	for (i = 0; i < fki_sensor_count; i++)
		if (fki_sysfs_int(fki_sensor_srcs[i].input, &values[i]) < 0)
			values[i] = INT_MIN;	/* gone (the device was unbound): the guest reports no reading */
	spin_lock_irqsave(&fki_sensor_lock, flags);
	for (i = 0; i < fki_sensor_count; i++)
		fki_sensor_cache[i].value = values[i];
	fki_sensor_jiffies = jiffies;
	spin_unlock_irqrestore(&fki_sensor_lock, flags);
}

static DECLARE_WORK(fki_sensors_work, fki_sensors_work_fn);

long fki_sensor_read(unsigned int index, struct fki_sensor *out)
{
	unsigned long flags;
	bool stale;

	if (!out)
		return -EINVAL;
	if (index >= fki_sensor_count)
		return -ENOENT;
	spin_lock_irqsave(&fki_sensor_lock, flags);
	*out = fki_sensor_cache[index];
	stale = time_after(jiffies, fki_sensor_jiffies + HZ);
	spin_unlock_irqrestore(&fki_sensor_lock, flags);
	if (stale)
		schedule_work(&fki_sensors_work);
	return 0;
}
EXPORT_SYMBOL(fki_sensor_read);

int fki_sensors_init(void)
{
	unsigned int t = 0, v = 0, c = 0, f = 0, i;

	fki_sensors_find();
	fki_sensor_jiffies = jiffies;
	for (i = 0; i < fki_sensor_count; i++) {
		t += fki_sensor_cache[i].kind == FKI_SENSOR_TEMP;
		v += fki_sensor_cache[i].kind == FKI_SENSOR_VOLTAGE;
		c += fki_sensor_cache[i].kind == FKI_SENSOR_CURRENT;
		f += fki_sensor_cache[i].kind == FKI_SENSOR_FAN;
	}
	pr_info("fki: %u host sensors from hwmon (%u temperatures, %u voltages, %u currents, %u fans)\n", fki_sensor_count, t, v,
		c, f);
	return 0;
}

void fki_sensors_exit(void)
{
	unsigned int i;

	cancel_work_sync(&fki_sensors_work);
	for (i = 0; i < fki_sensor_count; i++)
		filp_close(fki_sensor_srcs[i].input, NULL);
	fki_sensor_count = 0;
}
