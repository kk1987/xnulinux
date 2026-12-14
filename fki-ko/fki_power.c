// SPDX-License-Identifier: GPL-2.0-only
/*
 * Host power supply & battery telemetry for the foreign kernel (fki.h).
 *
 * Reads Linux's power_supply subsystem (ACPI batteries, AC mains, USB-C PD
 * adapters) in normal kworker process context, caches a compact snapshot
 * protected by a spinlock so fki_power_read() is safe from XNU's atomic
 * upcall context, and raises FKI_EVENT_POWER immediately on state changes
 * via power_supply_reg_notifier().
 */
#include "fki.h"
#include "fki_internal.h"
#include <linux/jiffies.h>
#include <linux/limits.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/power_supply.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/workqueue.h>

static DEFINE_SPINLOCK(fki_power_lock);
static struct fki_power_info fki_power_cache;
static unsigned long fki_power_last_jiffies;
static bool fki_power_ready;

#if IS_ENABLED(CONFIG_POWER_SUPPLY)

static bool psy_get_int(struct power_supply *psy, enum power_supply_property psp, int *out)
{
	union power_supply_propval val = { 0 };

	if (power_supply_get_property(psy, psp, &val) != 0)
		return false;
	*out = val.intval;
	return true;
}

static bool psy_get_str(struct power_supply *psy, enum power_supply_property psp, char *buf, size_t sz)
{
	union power_supply_propval val = { 0 };

	if (power_supply_get_property(psy, psp, &val) != 0 || !val.strval || !val.strval[0])
		return false;
	strscpy(buf, val.strval, sz);
	return true;
}

struct psy_scan {
	struct fki_power_info info;
	bool have_battery;
	bool have_mains;
	bool mains_online;
	bool usb_online;
};

static int fki_power_visit_psy(struct power_supply *psy, void *data)
{
	struct psy_scan *scan = data;
	struct fki_power_info *info = &scan->info;
	enum power_supply_type type;
	int val = 0;

	if (!psy || !psy->desc)
		return 0;

	/* Ignore peripheral batteries (Bluetooth mice/keyboards/controllers). */
	if (psy_get_int(psy, POWER_SUPPLY_PROP_SCOPE, &val) && val == POWER_SUPPLY_SCOPE_DEVICE)
		return 0;

	type = psy->desc->type;

	if (type == POWER_SUPPLY_TYPE_MAINS) {
		scan->have_mains = true;
		if (psy_get_int(psy, POWER_SUPPLY_PROP_ONLINE, &val) && val > 0)
			scan->mains_online = true;
		return 0;
	}

	if (type == POWER_SUPPLY_TYPE_USB || type == POWER_SUPPLY_TYPE_USB_DCP ||
	    type == POWER_SUPPLY_TYPE_USB_CDP || type == POWER_SUPPLY_TYPE_USB_ACA ||
	    type == POWER_SUPPLY_TYPE_USB_TYPE_C || type == POWER_SUPPLY_TYPE_USB_PD ||
	    type == POWER_SUPPLY_TYPE_USB_PD_DRP || type == POWER_SUPPLY_TYPE_APPLE_BRICK_ID) {
		int v_uv = 0, i_ua = 0, usb_type = 0;
		u32 mv, ma, watts;

		if (!psy_get_int(psy, POWER_SUPPLY_PROP_ONLINE, &val) || val <= 0)
			return 0;
		scan->usb_online = true;
		if (!psy_get_int(psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &v_uv) || v_uv <= 0)
			psy_get_int(psy, POWER_SUPPLY_PROP_VOLTAGE_MAX, &v_uv);
		if (!psy_get_int(psy, POWER_SUPPLY_PROP_CURRENT_NOW, &i_ua) || i_ua <= 0)
			psy_get_int(psy, POWER_SUPPLY_PROP_CURRENT_MAX, &i_ua);
		mv = v_uv > 0 ? (u32)(v_uv / 1000) : 0;
		ma = i_ua > 0 ? (u32)(i_ua / 1000) : 0;
		watts = (u32)div_u64((u64)mv * (u64)ma, 1000000ULL);
		if (watts >= info->adapter_watts && (watts > 0 || !info->adapter_mv)) {
			info->adapter_watts = watts;
			info->adapter_mv = mv;
			info->adapter_ma = ma;
		}
		if (type == POWER_SUPPLY_TYPE_USB_PD || type == POWER_SUPPLY_TYPE_USB_PD_DRP ||
		    (psy_get_int(psy, POWER_SUPPLY_PROP_USB_TYPE, &usb_type) &&
		     (usb_type == POWER_SUPPLY_USB_TYPE_PD ||
		      usb_type == POWER_SUPPLY_USB_TYPE_PD_DRP ||
		      usb_type == POWER_SUPPLY_USB_TYPE_PD_PPS)))
			info->flags |= FKI_POWER_ADAPTER_PD;
		return 0;
	}

	if (type != POWER_SUPPLY_TYPE_BATTERY || scan->have_battery)
		return 0;

	if (psy_get_int(psy, POWER_SUPPLY_PROP_PRESENT, &val) && val == 0)
		return 0;

	scan->have_battery = true;
	info->flags |= FKI_POWER_PRESENT;

	if (psy_get_int(psy, POWER_SUPPLY_PROP_STATUS, &val)) {
		if (val == POWER_SUPPLY_STATUS_CHARGING)
			info->flags |= FKI_POWER_CHARGING;
		else if (val == POWER_SUPPLY_STATUS_DISCHARGING)
			info->flags |= FKI_POWER_DISCHARGING;
		else if (val == POWER_SUPPLY_STATUS_FULL)
			info->flags |= FKI_POWER_FULL;
	}

	int v_now_uv = 0, v_design_uv = 0;
	u32 v_now_mv = 0, v_design_mv = 0;

	if (psy_get_int(psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &v_now_uv) && v_now_uv > 0)
		v_now_mv = (u32)(v_now_uv / 1000);
	if (psy_get_int(psy, POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN, &v_design_uv) && v_design_uv > 0)
		v_design_mv = (u32)(v_design_uv / 1000);
	if (!v_design_mv)
		v_design_mv = v_now_mv ? v_now_mv : 11400;
	info->voltage_mv = v_now_mv ? v_now_mv : v_design_mv;

	int charge_now = 0, charge_full = 0, charge_design = 0;
	int energy_now = 0, energy_full = 0, energy_design = 0;
	bool has_charge = psy_get_int(psy, POWER_SUPPLY_PROP_CHARGE_NOW, &charge_now) &&
			  psy_get_int(psy, POWER_SUPPLY_PROP_CHARGE_FULL, &charge_full) &&
			  charge_full > 0;
	bool has_energy = !has_charge &&
			  psy_get_int(psy, POWER_SUPPLY_PROP_ENERGY_NOW, &energy_now) &&
			  psy_get_int(psy, POWER_SUPPLY_PROP_ENERGY_FULL, &energy_full) &&
			  energy_full > 0;

	if (has_charge) {
		info->current_mah = charge_now > 0 ? (u32)(charge_now / 1000) : 0;
		info->max_mah = (u32)(charge_full / 1000);
		if (psy_get_int(psy, POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN, &charge_design) && charge_design > 0)
			info->design_mah = (u32)(charge_design / 1000);
		else
			info->design_mah = info->max_mah;
	} else if (has_energy) {
		/* uWh / mV == mAh (10^-6 / 10^-3 == 10^-3). */
		info->current_mah = energy_now > 0 ? (u32)div_u64((u64)energy_now, v_design_mv) : 0;
		info->max_mah = (u32)div_u64((u64)energy_full, v_design_mv);
		if (psy_get_int(psy, POWER_SUPPLY_PROP_ENERGY_FULL_DESIGN, &energy_design) && energy_design > 0)
			info->design_mah = (u32)div_u64((u64)energy_design, v_design_mv);
		else
			info->design_mah = info->max_mah;
	}

	if (psy_get_int(psy, POWER_SUPPLY_PROP_CAPACITY, &val) && val >= 0) {
		info->capacity_pct = val > 100 ? 100u : (u32)val;
	} else if (info->max_mah > 0) {
		u32 pct = (u32)div_u64((u64)info->current_mah * 100ULL + info->max_mah / 2, info->max_mah);
		info->capacity_pct = pct > 100 ? 100u : pct;
	}

	int cur_ua = 0, pwr_uw = 0;
	u32 abs_ma = 0;

	if (psy_get_int(psy, POWER_SUPPLY_PROP_CURRENT_NOW, &cur_ua)) {
		abs_ma = (u32)(abs(cur_ua) / 1000);
	} else if (psy_get_int(psy, POWER_SUPPLY_PROP_POWER_NOW, &pwr_uw) && info->voltage_mv > 0) {
		abs_ma = (u32)div_u64((u64)abs(pwr_uw), info->voltage_mv);
	}
	if (info->flags & FKI_POWER_CHARGING)
		info->amperage_ma = (int)abs_ma;
	else if (info->flags & FKI_POWER_DISCHARGING)
		info->amperage_ma = -(int)abs_ma;
	else
		info->amperage_ma = 0;

	int t_sec = -1;

	info->time_remaining_min = -1;
	if (info->flags & FKI_POWER_DISCHARGING) {
		if ((psy_get_int(psy, POWER_SUPPLY_PROP_TIME_TO_EMPTY_AVG, &t_sec) ||
		     psy_get_int(psy, POWER_SUPPLY_PROP_TIME_TO_EMPTY_NOW, &t_sec)) && t_sec >= 0) {
			info->time_remaining_min = t_sec / 60;
		} else if (has_energy && pwr_uw > 0 && energy_now > 0) {
			info->time_remaining_min = (int)div_u64((u64)energy_now * 60ULL, (u32)abs(pwr_uw));
		} else if (has_charge && cur_ua != 0 && charge_now > 0) {
			info->time_remaining_min = (int)div_u64((u64)charge_now * 60ULL, (u32)abs(cur_ua));
		}
	} else if (info->flags & FKI_POWER_CHARGING) {
		if ((psy_get_int(psy, POWER_SUPPLY_PROP_TIME_TO_FULL_AVG, &t_sec) ||
		     psy_get_int(psy, POWER_SUPPLY_PROP_TIME_TO_FULL_NOW, &t_sec)) && t_sec >= 0) {
			info->time_remaining_min = t_sec / 60;
		} else if (has_energy && pwr_uw > 0 && energy_full > energy_now) {
			info->time_remaining_min = (int)div_u64((u64)(energy_full - energy_now) * 60ULL, (u32)abs(pwr_uw));
		} else if (has_charge && cur_ua != 0 && charge_full > charge_now) {
			info->time_remaining_min = (int)div_u64((u64)(charge_full - charge_now) * 60ULL, (u32)abs(cur_ua));
		}
	}
	if (info->time_remaining_min > 1440)
		info->time_remaining_min = 1440;

	if (psy_get_int(psy, POWER_SUPPLY_PROP_CYCLE_COUNT, &val) && val >= 0)
		info->cycle_count = (u32)val;

	if (psy_get_int(psy, POWER_SUPPLY_PROP_TEMP, &val))
		info->temp_deci_c = val;
	else
		info->temp_deci_c = INT_MIN;

	psy_get_str(psy, POWER_SUPPLY_PROP_MANUFACTURER, info->manufacturer, sizeof(info->manufacturer));
	psy_get_str(psy, POWER_SUPPLY_PROP_MODEL_NAME, info->model, sizeof(info->model));
	psy_get_str(psy, POWER_SUPPLY_PROP_SERIAL_NUMBER, info->serial, sizeof(info->serial));

	return 0;
}

static bool fki_power_changed_significantly(const struct fki_power_info *a, const struct fki_power_info *b)
{
	if (a->flags != b->flags || a->capacity_pct != b->capacity_pct ||
	    a->time_remaining_min != b->time_remaining_min ||
	    a->adapter_watts != b->adapter_watts || a->cycle_count != b->cycle_count)
		return true;
	if (abs(a->amperage_ma - b->amperage_ma) >= 50)
		return true;
	return false;
}

static void fki_power_refresh(bool notify)
{
	struct psy_scan scan;
	struct fki_power_info prev;
	unsigned long flags;
	bool changed;

	memset(&scan, 0, sizeof(scan));
	scan.info.time_remaining_min = -1;
	scan.info.temp_deci_c = INT_MIN;

	power_supply_for_each_psy(&scan, fki_power_visit_psy);
	/*
	 * A mains supply (ACPI ADP*, fed by the EC's _PSR) decides whether
	 * the host runs on external power.  UCSI's USB-C source supplies can
	 * keep a partner registered after the charger is pulled, reporting
	 * online at 20 V/3 A while the battery discharges, so they only give
	 * the adapter's wattage.  Without a mains supply, any online
	 * supply counts.
	 */
	if (scan.have_mains ? scan.mains_online :
	    (scan.usb_online || power_supply_is_system_supplied() > 0)) {
		scan.info.flags |= FKI_POWER_AC_ONLINE;
	} else {
		scan.info.flags &= ~FKI_POWER_ADAPTER_PD;
		scan.info.adapter_watts = 0;
		scan.info.adapter_mv = 0;
		scan.info.adapter_ma = 0;
	}
	if ((scan.info.flags & FKI_POWER_PRESENT) &&
	    (scan.info.flags & FKI_POWER_AC_ONLINE) &&
	    !(scan.info.flags & FKI_POWER_CHARGING) &&
	    !(scan.info.flags & FKI_POWER_DISCHARGING) &&
	    scan.info.capacity_pct >= 100)
		scan.info.flags |= FKI_POWER_FULL;

	spin_lock_irqsave(&fki_power_lock, flags);
	prev = fki_power_cache;
	changed = !fki_power_ready || fki_power_changed_significantly(&prev, &scan.info);
	scan.info.seq = prev.seq + 1;
	fki_power_cache = scan.info;
	fki_power_last_jiffies = jiffies;
	fki_power_ready = true;
	spin_unlock_irqrestore(&fki_power_lock, flags);

	if (notify && changed)
		fki_event_raise(FKI_EVENT_POWER);
}

static void fki_power_work_fn(struct work_struct *work)
{
	(void)work;
	fki_power_refresh(true);
}

static DECLARE_DELAYED_WORK(fki_power_work, fki_power_work_fn);

static int fki_power_notify(struct notifier_block *nb, unsigned long event, void *data)
{
	(void)nb;
	(void)data;
	if (event == PSY_EVENT_PROP_CHANGED)
		mod_delayed_work(system_wq, &fki_power_work, msecs_to_jiffies(100));
	return NOTIFY_OK;
}

static struct notifier_block fki_power_nb = {
	.notifier_call = fki_power_notify,
};
static bool fki_power_nb_registered;

long fki_power_read(struct fki_power_info *out)
{
	unsigned long flags;
	bool stale = false;

	if (!out)
		return -EINVAL;
	spin_lock_irqsave(&fki_power_lock, flags);
	if (!fki_power_ready) {
		spin_unlock_irqrestore(&fki_power_lock, flags);
		return -ENODEV;
	}
	*out = fki_power_cache;
	stale = time_after(jiffies, fki_power_last_jiffies + 5 * HZ);
	spin_unlock_irqrestore(&fki_power_lock, flags);

	if (stale)
		schedule_delayed_work(&fki_power_work, 0);
	return 0;
}
EXPORT_SYMBOL(fki_power_read);

int fki_power_init(void)
{
	fki_power_refresh(false);
	if (power_supply_reg_notifier(&fki_power_nb) == 0)
		fki_power_nb_registered = true;
	if (fki_power_cache.flags & FKI_POWER_PRESENT)
		pr_info("fki: host battery detected (%u%%, %s, %u mAh / %u mAh, AC %s %u W)\n",
			fki_power_cache.capacity_pct,
			(fki_power_cache.flags & FKI_POWER_CHARGING) ? "charging" :
			(fki_power_cache.flags & FKI_POWER_DISCHARGING) ? "discharging" :
			(fki_power_cache.flags & FKI_POWER_FULL) ? "full" : "idle",
			fki_power_cache.current_mah, fki_power_cache.max_mah,
			(fki_power_cache.flags & FKI_POWER_AC_ONLINE) ? "online" : "offline",
			fki_power_cache.adapter_watts);
	return 0;
}

void fki_power_exit(void)
{
	if (fki_power_nb_registered) {
		power_supply_unreg_notifier(&fki_power_nb);
		fki_power_nb_registered = false;
	}
	cancel_delayed_work_sync(&fki_power_work);
	fki_power_ready = false;
}

#else /* !CONFIG_POWER_SUPPLY */

long fki_power_read(struct fki_power_info *out)
{
	(void)out;
	return -ENODEV;
}
EXPORT_SYMBOL(fki_power_read);

int fki_power_init(void) { return 0; }
void fki_power_exit(void) {}

#endif
