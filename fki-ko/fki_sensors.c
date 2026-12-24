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
 *
 * NVIDIA's N1X and GB10 have more in a page of firmware-updated memory, the first memory resource of the ACPI device
 * NVDA8810 (Windows' nvpcf.sys samples it): the SoC's power and the system's, the SoC's hottest junction and its GPU's
 * temperature. No hwmon driver shows them, so they come from that page, read with readl() by the same kworker, as
 * sensors named "spbm <field>" after the DSDT's names for the fields. Read once at load, a page that does not look
 * like one (a junction temperature outside -40..150 C) is left out.
 */
#include "fki.h"
#include "fki_internal.h"
#include <linux/acpi.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/limits.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#define FKI_HWMON_DEVICES 32	/* hwmon0..hwmon31 are looked at; the numbers can have gaps */
#define FKI_HWMON_CHANNELS 16	/* channels of one kind per device */

struct fki_sensor_src {
	struct file *input;	/* the _input attribute, opened at load; NULL for a field of the SoC page */
	unsigned int kind;
	unsigned int spbm;	/* the SoC page field's offset */
};

/* the SoC page's fields: offset, kind, name; temperatures in 0.1 K, power in milliwatts */
static const struct { unsigned int off, kind; const char *name; } fki_spbm_fields[] = {
	{ 0x818, FKI_SENSOR_TEMP, "PTJK" },	/* the SoC's hottest junction */
	{ 0x830, FKI_SENSOR_TEMP, "PGPU" },	/* the SoC's GPU */
	{ 0x800, FKI_SENSOR_POWER, "EPL1" },	/* the SoC's power, an average over about 8 s */
	{ 0x80c, FKI_SENSOR_POWER, "ESP1" },	/* the system's power, a slower average */
};
static void __iomem *fki_spbm;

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

/* a field of the SoC page in fki_sensor's units */
static int fki_spbm_value(unsigned int off, unsigned int kind)
{
	u32 v = readl(fki_spbm + off);

	return kind == FKI_SENSOR_TEMP ? (int)v * 100 - 273150 : (int)min_t(u32, v, INT_MAX);
}

#ifdef CONFIG_ACPI
static int fki_spbm_resource(struct acpi_resource *ares, void *data)
{
	struct resource *first = data, r;

	if (!first->flags && acpi_dev_resource_memory(ares, &r))
		*first = r;
	return 1;	/* not to the list */
}

static void fki_spbm_find(void)
{
	struct acpi_device *adev = acpi_dev_get_first_match_dev("NVDA8810", NULL, -1);
	struct resource r = {};
	LIST_HEAD(list);
	unsigned int i;
	int tj;

	if (!adev)
		return;
	if (acpi_dev_get_resources(adev, &list, fki_spbm_resource, &r) < 0 || !r.flags || resource_size(&r) < 0x1000) {
		pr_info("fki: ACPI NVDA8810 has no SoC power page\n");
		goto out;
	}
	fki_spbm = ioremap(r.start, 0x1000);
	if (!fki_spbm) {
		pr_warn("fki: the SoC power page at %pa cannot be mapped\n", &r.start);
		goto out;
	}
	tj = fki_spbm_value(0x818, FKI_SENSOR_TEMP);
	if (tj < -40000 || tj > 150000) {
		pr_info("fki: the SoC power page at %pa reads a junction temperature of %d mC: left out\n", &r.start, tj);
		iounmap(fki_spbm);
		fki_spbm = NULL;
		goto out;
	}
	for (i = 0; i < ARRAY_SIZE(fki_spbm_fields); i++) {
		if (fki_sensor_count == FKI_SENSORS_MAX) {
			pr_warn("fki: more than %d host sensors: spbm %s and later ones left out\n", FKI_SENSORS_MAX,
				fki_spbm_fields[i].name);
			break;
		}
		fki_sensor_srcs[fki_sensor_count] = (struct fki_sensor_src){ .kind = fki_spbm_fields[i].kind,
									     .spbm = fki_spbm_fields[i].off };
		fki_sensor_cache[fki_sensor_count].kind = fki_spbm_fields[i].kind;
		fki_sensor_cache[fki_sensor_count].value = fki_spbm_value(fki_spbm_fields[i].off, fki_spbm_fields[i].kind);
		snprintf(fki_sensor_cache[fki_sensor_count].name, sizeof(fki_sensor_cache[0].name), "spbm %s",
			 fki_spbm_fields[i].name);
		fki_sensor_count++;
	}
out:
	acpi_dev_free_resource_list(&list);
	acpi_dev_put(adev);
}
#else
static void fki_spbm_find(void) {}
#endif

static void fki_sensors_work_fn(struct work_struct *work)
{
	int values[FKI_SENSORS_MAX];
	unsigned long flags;
	unsigned int i;

	(void)work;
	for (i = 0; i < fki_sensor_count; i++)
		if (!fki_sensor_srcs[i].input)
			values[i] = fki_spbm_value(fki_sensor_srcs[i].spbm, fki_sensor_srcs[i].kind);
		else if (fki_sysfs_int(fki_sensor_srcs[i].input, &values[i]) < 0)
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
		fki_queue_work(NULL, &fki_sensors_work);
	return 0;
}
EXPORT_SYMBOL(fki_sensor_read);

int fki_sensors_init(void)
{
	unsigned int t = 0, v = 0, c = 0, f = 0, p = 0, i;

	fki_sensors_find();
	fki_spbm_find();
	fki_sensor_jiffies = jiffies;
	for (i = 0; i < fki_sensor_count; i++) {
		t += fki_sensor_cache[i].kind == FKI_SENSOR_TEMP;
		v += fki_sensor_cache[i].kind == FKI_SENSOR_VOLTAGE;
		c += fki_sensor_cache[i].kind == FKI_SENSOR_CURRENT;
		f += fki_sensor_cache[i].kind == FKI_SENSOR_FAN;
		p += fki_sensor_cache[i].kind == FKI_SENSOR_POWER;
	}
	pr_info("fki: %u host sensors (%u temperatures, %u voltages, %u currents, %u fans, %u power)%s\n", fki_sensor_count, t, v,
		c, f, p, fki_spbm ? ", the SoC power page among them" : "");
	return 0;
}

void fki_sensors_exit(void)
{
	unsigned int i;

	cancel_work_sync(&fki_sensors_work);
	for (i = 0; i < fki_sensor_count; i++)
		if (fki_sensor_srcs[i].input)
			filp_close(fki_sensor_srcs[i].input, NULL);
	fki_sensor_count = 0;
	if (fki_spbm)
		iounmap(fki_spbm);
	fki_spbm = NULL;
}
