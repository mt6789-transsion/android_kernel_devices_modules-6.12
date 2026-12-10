// SPDX-License-Identifier: GPL-2.0
/*
 * Transsion RFC adapter, using the existing MediaTek adapter class.
 *
 * Wire format and register meanings were recovered from the X6837 5.10
 * rfc_ta and pca_rfc_ta modules. The CP handshake follows tran_usb_ctrl.
 * RFC is not USB PD: APDO operation names below are adapter-class requests.
 */
#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/phy/phy.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pm_wakeup.h>
#include <linux/power_supply.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#include <tcpm.h>
#include <tcpci_core.h>
#include "../../phy/mediatek/phy-mtk-io.h"
#include "adapter_class.h"
#include "charger_class.h"

#define RFC_MANUFACTURER		0xa2
#define RFC_POWER		0xa4
#define RFC_MAX_VI		0xa5
#define RFC_MIN_VI		0xa6
#define RFC_OUTPUT_VI		0xa7
#define RFC_STATUS		0xa8
#define RFC_TEMPERATURE		0xa9
#define RFC_MODE		0xb1
#define RFC_TARGET_VI		0xb2
#define RFC_WATCHDOG		0xb3
#define RFC_WATCHDOG_ENABLE	BIT(1)
#define RFC_RETRIES		5
#define RFC_MAX_DATA		8

struct mtk_rfc {
	struct i2c_client *client;
	struct adapter_device *adapter;
	struct charger_device *cp;
	struct charger_device *primary;
	struct tcpc_device *tcpc;
	struct power_supply *psy;
	struct phy *phy;
	struct wakeup_source *ws;
	struct notifier_block tcp_nb;
	struct notifier_block psy_nb;
	struct work_struct detach_work;
	struct delayed_work limit_work;
	/* Serializes complete operations, including write/readback and handshake. */
	struct mutex lock;
	atomic_t generation;
	atomic_t cable_generation;
	unsigned int session_generation;
	unsigned int budget_generation;
	bool suspended;
	bool stopping;
	bool routed;
	bool authenticated;
	bool charging;
	bool budget_started;
	bool exhausted;
	unsigned long deadline;
	u32 vmin, vmax, imin, imax;
	u32 watts, duration;
	u32 vstep, istep, igap, igap_cv;
	bool power_limited, meas_cap, status_cap, cc_cap, s65w;
};

/* CRC-8 MSB, polynomial 0x07, initial remainder zero (not SMBus PEC). */
static u8 rfc_crc(const u8 *data, size_t size)
{
	u8 crc = 0;
	int bit;

	while (size--) {
		crc ^= *data++;
		for (bit = 0; bit < 8; bit++)
			crc = (crc << 1) ^ ((crc & 0x80) ? 0x07 : 0);
	}
	return crc;
}

static bool rfc_sink(struct mtk_rfc *rfc)
{
	u8 state = tcpm_inquire_typec_attach_state(rfc->tcpc);

	return state == TYPEC_ATTACHED_SNK ||
	       state == TYPEC_ATTACHED_NORP_SRC ||
	       state == TYPEC_ATTACHED_CUSTOM_SRC;
}

static int rfc_dcp(struct mtk_rfc *rfc)
{
	union power_supply_propval val;
	int ret;

	if (!rfc_sink(rfc) || tcpm_inquire_pd_connected(rfc->tcpc) ||
	    tcpm_inquire_pd_prev_connected(rfc->tcpc))
		return -ENOTCONN;
	ret = power_supply_get_property(rfc->psy, POWER_SUPPLY_PROP_ONLINE, &val);
	if (ret)
		return ret;
	if (!val.intval)
		return -ENOTCONN;
	ret = power_supply_get_property(rfc->psy, POWER_SUPPLY_PROP_TYPE, &val);
	if (ret)
		return ret;
	if (val.intval != POWER_SUPPLY_TYPE_USB_DCP)
		return -ENOTCONN;
	ret = power_supply_get_property(rfc->psy, POWER_SUPPLY_PROP_USB_TYPE, &val);
	if (ret)
		return ret;
	return val.intval == POWER_SUPPLY_USB_TYPE_DCP ? 0 : -ENOTCONN;
}

static int rfc_connected(struct mtk_rfc *rfc)
{
	if (rfc->stopping)
		return -ESHUTDOWN;
	if (rfc->suspended)
		return -EHOSTDOWN;
	if (rfc->session_generation != atomic_read(&rfc->generation))
		return -ENOTCONN;
	return rfc_dcp(rfc);
}

static int rfc_ready(struct mtk_rfc *rfc)
{
	int ret = rfc_connected(rfc);

	if (ret)
		return ret;
	if (!rfc->authenticated)
		return -EACCES;
	if (rfc->exhausted || time_after_eq(jiffies, rfc->deadline))
		return -ETIME;
	return 0;
}

/* Keep the paired CP gate held across retries, as in the X6837 transport. */
static int rfc_transfer(struct mtk_rfc *rfc, u8 reg, void *data,
			size_t size, bool write)
{
	u8 tx[RFC_MAX_DATA + 3], rx[RFC_MAX_DATA + 1];
	int ret = -EIO, close_ret, attempt;
	size_t tx_size;

	lockdep_assert_held(&rfc->lock);
	if (!size || size > RFC_MAX_DATA)
		return -EINVAL;
	tx[0] = reg;
	if (write) {
		tx[1] = size;
		memcpy(tx + 2, data, size);
		tx_size = size + 3;
	} else {
		tx_size = 2;
	}
	tx[tx_size - 1] = rfc_crc(tx, tx_size - 1);

	ret = rfc_connected(rfc);
	if (ret)
		return ret;
	ret = charger_dev_i2c_trans(rfc->cp, true);
	if (ret)
		goto close_gate;
	for (attempt = 0; attempt < RFC_RETRIES; attempt++) {
		ret = rfc_connected(rfc);
		if (ret)
			goto close_gate;
		ret = i2c_master_send(rfc->client, tx, tx_size);
		if (ret != (int)tx_size) {
			ret = ret < 0 ? ret : -EIO;
			goto retry;
		}
		if (!write) {
			usleep_range(800, 1000);
			ret = rfc_connected(rfc);
			if (ret)
				goto close_gate;
			ret = i2c_master_recv(rfc->client, rx, size + 1);
			if (ret != (int)size + 1) {
				ret = ret < 0 ? ret : -EIO;
				goto retry;
			}
			if (rfc_crc(rx, size) != rx[size]) {
				ret = -EBADMSG;
				goto retry;
			}
		}
		ret = rfc_connected(rfc);
		if (!ret)
			break;
retry:
		if (attempt + 1 < RFC_RETRIES) {
			if (attempt < 2)
				udelay(20);
			else
				usleep_range(500, 1000);
		}
	}
close_gate:
	/* Even a failed true call retains the HL7138 I/O mutex. */
	close_ret = charger_dev_i2c_trans(rfc->cp, false);
	usleep_range(800, 1000);
	if (close_ret)
		return close_ret;
	if (!ret && !write)
		memcpy(data, rx, size);
	return ret;
}

static int rfc_read(struct mtk_rfc *rfc, u8 reg, void *data, size_t size)
{
	return rfc_transfer(rfc, reg, data, size, false);
}

static int rfc_write_verify(struct mtk_rfc *rfc, u8 reg, const void *data,
			    size_t size)
{
	u8 rx[RFC_MAX_DATA], tx[RFC_MAX_DATA];
	int ret = -EIO, attempt;

	if (!size || size > sizeof(tx))
		return -EINVAL;
	memcpy(tx, data, size);
	for (attempt = 0; attempt < RFC_RETRIES; attempt++) {
		ret = rfc_transfer(rfc, reg, tx, size, true);
		if (!ret)
			ret = rfc_read(rfc, reg, rx, size);
		if (!ret && !memcmp(tx, rx, size))
			return 0;
		if (!ret)
			ret = -EIO;
		if (attempt + 1 < RFC_RETRIES)
			udelay(20);
	}
	return ret;
}

static int rfc_read32(struct mtk_rfc *rfc, u8 reg, u32 *value)
{
	u8 data[4];
	int ret = rfc_read(rfc, reg, data, sizeof(data));

	if (!ret)
		*value = get_unaligned_le32(data);
	return ret;
}

static int rfc_target(struct mtk_rfc *rfc, int mv, int ma)
{
	u8 data[4];

	if (mv < rfc->vmin || mv > rfc->vmax ||
	    ma < rfc->imin || ma > rfc->imax)
		return -ERANGE;
	if (rfc->power_limited && (u64)mv * ma > (u64)rfc->watts * 1000000)
		return -ERANGE;
	put_unaligned_le16(mv, data);
	put_unaligned_le16(ma, data + 2);
	return rfc_write_verify(rfc, RFC_TARGET_VI, data, sizeof(data));
}

static int rfc_watchdog_enable(struct mtk_rfc *rfc, bool en)
{
	u8 mode;
	int ret;

	ret = rfc_read(rfc, RFC_MODE, &mode, sizeof(mode));
	if (ret)
		return ret;
	mode = en ? mode | RFC_WATCHDOG_ENABLE : mode & ~RFC_WATCHDOG_ENABLE;
	return rfc_write_verify(rfc, RFC_MODE, &mode, sizeof(mode));
}

/* Stock hard reset is a verified safe-voltage request, not a new opcode. */
static int rfc_reset(struct mtk_rfc *rfc)
{
	int ret, target_ret;

	ret = rfc_watchdog_enable(rfc, false);
	target_ret = rfc_target(rfc, 5300, 3000);
	return ret ? ret : target_ret;
}

static int rfc_release(struct mtk_rfc *rfc)
{
	int ret = 0, tmp;

	rfc->authenticated = false;
	rfc->charging = false;
	cancel_delayed_work(&rfc->limit_work);
	if (!rfc->routed)
		return 0;
	/* i2c_trans(false) is only valid paired with true in rfc_transfer. */
	ret = charger_dev_set_rfc_dp_dm(rfc->cp, DPDM_HIZ, DPDM_HIZ, true);
	/* Leave the USB PHY in normal USB mode, as on BC1.2 detach. */
	tmp = phy_set_mode_ext(rfc->phy, PHY_MODE_USB_DEVICE, PHY_MODE_BC11_SW_CLR);
	if (!ret)
		ret = tmp;
	rfc->routed = !!ret;
	if (ret)
		dev_err(&rfc->client->dev, "failed to release RFC route: %d\n", ret);
	return ret;
}

static int rfc_handshake(struct mtk_rfc *rfc)
{
	int ret, dp, dm;

	ret = rfc_connected(rfc);
	if (ret)
		return ret;
	/* SC8950 keeps BC1.2 ownership for DCP. Release it before CP pulses. */
	rfc->routed = true;
	ret = charger_dev_enable_dcp(rfc->primary, false);
	if (ret && ret != -EOPNOTSUPP)
		return ret;
	ret = phy_set_mode_ext(rfc->phy, PHY_MODE_USB_DEVICE, PHY_MODE_BC11_SW_CLR);
	if (ret)
		return ret;
	ret = charger_dev_set_rfc_dp_dm(rfc->cp, DPDM_3P3V, DPDM_3P3V, true);
	if (ret)
		return ret;
	msleep(20);
	ret = rfc_connected(rfc);
	if (ret)
		return ret;
	ret = charger_dev_set_rfc_dp_dm(rfc->cp, DPDM_0V, DPDM_3P3V, false);
	if (ret)
		return ret;
	usleep_range(5000, 5500);
	dp = charger_dev_get_rfc_dp_dm(rfc->cp, true);
	dm = charger_dev_get_rfc_dp_dm(rfc->cp, false);
	if (dp < 0 || dm < 0)
		return dp < 0 ? dp : dm;
	if (dp || !dm)
		return -ENODEV;
	ret = rfc_connected(rfc);
	if (ret)
		return ret;
	ret = charger_dev_set_rfc_dp_dm(rfc->cp, DPDM_3P3V, DPDM_3P3V, false);
	if (ret)
		return ret;
	msleep(20);
	dp = charger_dev_get_rfc_dp_dm(rfc->cp, true);
	dm = charger_dev_get_rfc_dp_dm(rfc->cp, false);
	if (dp < 0 || dm < 0)
		return dp < 0 ? dp : dm;
	if (!dp || !dm)
		return -ENODEV;
	return rfc_connected(rfc);
}

static u32 rfc_power_duration(u32 status, u32 watts)
{
	u32 minutes = (status >> 12) & 0xf;

	if (minutes)
		return minutes * 60;
	/* Legacy unmarked adapters: stock rfc_prop_ta_get_max_power_duration. */
	switch (watts) {
	case 25:
		return 1800;
	case 33:
		return 1200;
	case 45:
		return 900;
	case 120:
		return 180;
	case 180:
		return 60;
	default:
		return 300;
	}
}

static void rfc_auth_data(struct mtk_rfc *rfc, struct adapter_auth_data *data)
{
	data->vta_min = rfc->vmin;
	data->vta_max = rfc->vmax;
	data->ita_max = rfc->imax;
	data->pwr_lmt = rfc->power_limited;
	data->pdp = rfc->watts;
	data->support_meas_cap = rfc->meas_cap;
	data->support_status = rfc->status_cap;
	data->support_cc = rfc->cc_cap;
	data->vta_step = rfc->vstep;
	data->ita_step = rfc->istep;
	data->ita_gap_per_vstep = rfc->igap;
	adapter_dev_set_rfc_auth_meta(rfc->adapter, rfc->igap_cv, rfc->duration);
}

static int rfc_check_caps(struct mtk_rfc *rfc, struct adapter_auth_data *data)
{
	if (data->vcap_min <= 0 || data->vcap_max < data->vcap_min ||
	    data->icap_min <= 0)
		return -EINVAL;
	if (!rfc->vmin || rfc->vmin > rfc->vmax || !rfc->imax ||
	    rfc->imin > rfc->imax || rfc->vmin > data->vcap_min ||
	    rfc->vmax < data->vcap_max || rfc->imax < data->icap_min ||
	    rfc->imin > data->icap_min || !rfc->watts || rfc->watts > U8_MAX ||
	    (rfc->s65w && rfc->vmax < 12001))
		return -ERANGE;
	return 0;
}

static int rfc_authentication(struct adapter_device *adapter,
			      struct adapter_auth_data *data)
{
	struct mtk_rfc *rfc = adapter_dev_get_drvdata(adapter);
	u8 manufacturer[8], power[2];
	u32 min_vi, max_vi, status;
	int ret;

	if (!data)
		return -EINVAL;
	mutex_lock(&rfc->lock);
	__pm_stay_awake(rfc->ws);
	if (rfc->authenticated && !rfc_ready(rfc)) {
		ret = rfc_check_caps(rfc, data);
		if (!ret)
			rfc_auth_data(rfc, data);
		goto out;
	}
	if (rfc->authenticated && !rfc_connected(rfc))
		rfc_reset(rfc);
	ret = rfc_release(rfc);
	if (ret)
		goto out;
	rfc->session_generation = atomic_read(&rfc->generation);
	if (rfc->budget_generation != atomic_read(&rfc->cable_generation)) {
		rfc->budget_generation = atomic_read(&rfc->cable_generation);
		rfc->budget_started = false;
		rfc->exhausted = false;
	}
	if (rfc->exhausted || (rfc->budget_started &&
			      time_after_eq(jiffies, rfc->deadline))) {
		ret = -ETIME;
		goto out;
	}
	ret = rfc_handshake(rfc);
	if (ret)
		goto fail;
	ret = rfc_read32(rfc, RFC_MIN_VI, &min_vi);
	if (ret)
		goto fail;
	ret = rfc_read(rfc, RFC_MANUFACTURER, manufacturer, sizeof(manufacturer));
	if (ret)
		goto fail;
	ret = rfc_read32(rfc, RFC_MAX_VI, &max_vi);
	if (ret)
		goto fail;
	ret = rfc_read(rfc, RFC_POWER, power, sizeof(power));
	if (ret)
		goto fail;
	ret = rfc_read32(rfc, RFC_STATUS, &status);
	if (ret)
		goto fail;
	rfc->vmin = min_vi & 0xffff;
	rfc->imin = min_vi >> 16;
	rfc->vmax = max_vi & 0xffff;
	rfc->imax = max_vi >> 16;
	rfc->watts = get_unaligned_le16(power) / 10;
	rfc->duration = rfc_power_duration(status, rfc->watts);
	ret = rfc_check_caps(rfc, data);
	if (ret)
		goto fail;
	/* The only adapter-specific initialization in stock pca_rfc_ta. */
	if (!memcmp(manufacturer, "ABCDIP33", sizeof(manufacturer))) {
		ret = rfc_target(rfc, 5500, 2200);
		if (ret)
			goto fail;
	}
	ret = rfc_connected(rfc);
	if (ret)
		goto fail;
	rfc->authenticated = true;
	if (!rfc->budget_started) {
		rfc->deadline = jiffies + msecs_to_jiffies(rfc->duration * 1000);
		rfc->budget_started = true;
	}
	rfc_auth_data(rfc, data);
	mod_delayed_work(system_wq, &rfc->limit_work,
			 time_after(rfc->deadline, jiffies) ? rfc->deadline - jiffies : 1);
	dev_info(&rfc->client->dev,
		 "RFC %.8s: %u-%u mV, %u-%u mA, %u W, %u s\n",
		 manufacturer, rfc->vmin, rfc->vmax,
		 rfc->imin, rfc->imax, rfc->watts, rfc->duration);
	goto out;
fail:
	rfc_release(rfc);
out:
	__pm_relax(rfc->ws);
	mutex_unlock(&rfc->lock);
	return ret;
}

/* All adapter callbacks use the same operation lock and wakeup source. */
static int rfc_begin(struct mtk_rfc *rfc)
{
	mutex_lock(&rfc->lock);
	__pm_stay_awake(rfc->ws);
	return rfc_ready(rfc);
}

static int rfc_end(struct mtk_rfc *rfc, int ret)
{
	/*
	 * Match stock 5.10 rfc_ta/pca_rfc_ta: do not tear down the RFC route
	 * on transient I2C/CRC errors (-ENXIO, -EIO, -EBADMSG, etc.), which
	 * would drop DP/DM to Hi-Z and kick the charger back to 5V.
	 * Only release on disconnect, shutdown, suspend, or power-budget expiry.
	 */
	if (ret == -ENOTCONN || ret == -ESHUTDOWN || ret == -EHOSTDOWN ||
	    ret == -ETIME) {
		if (ret == -ETIME)
			rfc->exhausted = true;
		if (rfc->authenticated && !rfc_connected(rfc))
			rfc_reset(rfc);
		rfc_release(rfc);
	}
	__pm_relax(rfc->ws);
	mutex_unlock(&rfc->lock);
	return ret;
}

static int rfc_get_output(struct adapter_device *adapter, int *mv, int *ma)
{
	struct mtk_rfc *rfc = adapter_dev_get_drvdata(adapter);
	u32 vi;
	int ret;

	if (!mv || !ma)
		return -EINVAL;
	ret = rfc_begin(rfc);
	if (!ret)
		ret = rfc_read32(rfc, RFC_OUTPUT_VI, &vi);
	if (!ret) {
		*mv = vi & 0xffff;
		*ma = vi >> 16;
	}
	return rfc_end(rfc, ret);
}

static int rfc_get_status(struct adapter_device *adapter,
			  struct adapter_status *status)
{
	struct mtk_rfc *rfc = adapter_dev_get_drvdata(adapter);
	u32 flags;
	u8 temperature[2];
	int ret;

	if (!status)
		return -EINVAL;
	ret = rfc_begin(rfc);
	if (!ret)
		ret = rfc_read32(rfc, RFC_STATUS, &flags);
	if (!ret)
		ret = rfc_read(rfc, RFC_TEMPERATURE, temperature, sizeof(temperature));
	if (!ret) {
		status->temperature = temperature[0];
		status->ocp = !!(flags & BIT(20));
		status->otp = !!(flags & (BIT(17) | BIT(18)));
		status->ovp = !!(flags & BIT(16));
	}
	return rfc_end(rfc, ret);
}

static int rfc_is_cc(struct adapter_device *adapter, bool *cc)
{
	struct mtk_rfc *rfc = adapter_dev_get_drvdata(adapter);
	u32 status;
	int ret;

	if (!cc)
		return -EINVAL;
	ret = rfc_begin(rfc);
	if (!ret)
		ret = rfc_read32(rfc, RFC_STATUS, &status);
	if (!ret)
		*cc = !!(status & BIT(0));
	return rfc_end(rfc, ret);
}

static int rfc_set_cap(struct adapter_device *adapter, enum adapter_cap_type type,
			int mv, int ma)
{
	struct mtk_rfc *rfc = adapter_dev_get_drvdata(adapter);
	int ret = rfc_begin(rfc);

	if (!ret) {
		switch (type) {
		case MTK_PD_APDO_START:
		case MTK_PD_APDO:
		case MTK_PD_APDO_END:
			ret = rfc_target(rfc, mv, ma);
			if (!ret)
				rfc->charging = type != MTK_PD_APDO_END;
			break;
		default:
			ret = -EOPNOTSUPP;
		}
	}
	/* Stock END uses the same VI register; never invent an output-off opcode. */
	return rfc_end(rfc, ret);
}

static int rfc_set_wdt(struct adapter_device *adapter, u32 ms)
{
	struct mtk_rfc *rfc = adapter_dev_get_drvdata(adapter);
	u8 data[2];
	int ret = rfc_begin(rfc);

	if (!ret && (!ms || ms > U16_MAX))
		ret = -ERANGE;
	if (!ret) {
		put_unaligned_le16(ms, data);
		ret = rfc_write_verify(rfc, RFC_WATCHDOG, data, sizeof(data));
	}
	return rfc_end(rfc, ret);
}

static int rfc_enable_wdt(struct adapter_device *adapter, bool en)
{
	struct mtk_rfc *rfc = adapter_dev_get_drvdata(adapter);
	int ret = rfc_begin(rfc);

	if (!ret)
		ret = rfc_watchdog_enable(rfc, en);
	/* PE5 disables the watchdog after the END voltage request. */
	if (!ret && !en && !rfc->charging)
		ret = rfc_release(rfc);
	return rfc_end(rfc, ret);
}

static int rfc_hardreset(struct adapter_device *adapter)
{
	struct mtk_rfc *rfc = adapter_dev_get_drvdata(adapter);
	int ret = rfc_begin(rfc);

	if (!ret)
		ret = rfc_reset(rfc);
	if (!ret)
		ret = rfc_release(rfc);
	return rfc_end(rfc, ret);
}

static const struct adapter_ops rfc_ops = {
	.authentication = rfc_authentication,
	.get_status = rfc_get_status,
	.get_output = rfc_get_output,
	.is_cc = rfc_is_cc,
	.set_cap = rfc_set_cap,
	.set_wdt = rfc_set_wdt,
	.enable_wdt = rfc_enable_wdt,
	.send_hardreset = rfc_hardreset,
};

static void rfc_detach_work(struct work_struct *work)
{
	struct mtk_rfc *rfc = container_of(work, struct mtk_rfc, detach_work);
	bool notify = false;

	mutex_lock(&rfc->lock);
	__pm_stay_awake(rfc->ws);
	if (rfc->session_generation != atomic_read(&rfc->generation)) {
		notify = rfc->authenticated;
		rfc_release(rfc);
	}
	__pm_relax(rfc->ws);
	mutex_unlock(&rfc->lock);
	if (notify)
		srcu_notifier_call_chain(&rfc->adapter->evt_nh, TA_DETACH, NULL);
}

static void rfc_limit_work(struct work_struct *work)
{
	struct mtk_rfc *rfc = container_of(to_delayed_work(work),
					   struct mtk_rfc, limit_work);
	bool notify = false;

	mutex_lock(&rfc->lock);
	__pm_stay_awake(rfc->ws);
	if (rfc->authenticated && time_after_eq(jiffies, rfc->deadline)) {
		rfc->exhausted = true;
		notify = true;
		if (!rfc_connected(rfc))
			rfc_reset(rfc);
		rfc_release(rfc);
	}
	__pm_relax(rfc->ws);
	mutex_unlock(&rfc->lock);
	if (notify)
		srcu_notifier_call_chain(&rfc->adapter->evt_nh, TA_DETACH, NULL);
}

static void rfc_invalidate(struct mtk_rfc *rfc)
{
	atomic_inc(&rfc->generation);
	schedule_work(&rfc->detach_work);
}

static int rfc_tcp_notify(struct notifier_block *nb, unsigned long event, void *data)
{
	struct mtk_rfc *rfc = container_of(nb, struct mtk_rfc, tcp_nb);
	struct tcp_notify *notify = data;

	switch (event) {
	case TCP_NOTIFY_TYPEC_STATE:
		if (notify->typec_state.new_state == TYPEC_UNATTACHED)
			atomic_inc(&rfc->cable_generation);
		rfc_invalidate(rfc);
		break;
	case TCP_NOTIFY_PD_STATE:
		if (notify->pd_state.connected != PD_CONNECT_NONE &&
		    notify->pd_state.connected != PD_CONNECT_TYPEC_ONLY_SNK &&
		    notify->pd_state.connected != PD_CONNECT_TYPEC_ONLY_SNK_DFT)
			rfc_invalidate(rfc);
		break;
	default:
		break;
	}
	return NOTIFY_OK;
}

static int rfc_psy_notify(struct notifier_block *nb, unsigned long event, void *data)
{
	struct mtk_rfc *rfc = container_of(nb, struct mtk_rfc, psy_nb);

	if (event == PSY_EVENT_PROP_CHANGED && data == rfc->psy && rfc_dcp(rfc))
		rfc_invalidate(rfc);
	return NOTIFY_OK;
}

static int rfc_parse_dt(struct mtk_rfc *rfc, const char **name)
{
	struct device_node *np;
	u32 control_type;
	int ret;

	/* Other boards need their own GPIO/analog-switch routing implementation. */
	np = of_find_node_by_name(NULL, "usb_control");
	if (!np)
		return -ENODEV;
	ret = of_property_read_u32(np, "rfc_control_type", &control_type);
	of_node_put(np);
	if (ret || control_type != 1)
		return ret ? ret : -EOPNOTSUPP;
	np = of_find_compatible_node(NULL, NULL, "richtek,pca_rfc_ta");
	if (!np || !of_device_is_available(np)) {
		of_node_put(np);
		return -ENODEV;
	}
	ret = of_property_read_string(np, "adapter_name", name);
	if (ret)
		goto out;
	ret = of_property_read_u32(np, "vta_step", &rfc->vstep);
	if (ret)
		goto out;
	ret = of_property_read_u32(np, "ita_step", &rfc->istep);
	if (ret)
		goto out;
	ret = of_property_read_u32(np, "ita_gap_per_vstep", &rfc->igap);
	if (ret)
		goto out;
	ret = of_property_read_u32(np, "ita_gap_cv_mode", &rfc->igap_cv);
	if (ret)
		goto out;
	if (!rfc->vstep || !rfc->istep || !rfc->igap || !rfc->igap_cv) {
		ret = -EINVAL;
		goto out;
	}
	rfc->cc_cap = of_property_read_bool(np, "support_cc");
	rfc->s65w = of_property_read_bool(np, "support_s65w");
	rfc->power_limited = of_property_read_bool(np, "pwr_lmt");
	rfc->meas_cap = of_property_read_bool(np, "support_meas_cap");
	rfc->status_cap = of_property_read_bool(np, "support_status");
out:
	of_node_put(np);
	return ret;
}

static int rfc_pinctrl(struct device *dev)
{
	struct pinctrl *pinctrl;
	struct pinctrl_state *state;
	static const char * const names[] = { "i2c_sda_mode", "i2c_sclk_mode" };
	int i, ret;

	pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(pinctrl))
		return PTR_ERR(pinctrl);
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		state = pinctrl_lookup_state(pinctrl, names[i]);
		if (IS_ERR(state))
			return PTR_ERR(state);
		ret = pinctrl_select_state(pinctrl, state);
		if (ret)
			return ret;
	}
	return 0;
}

static void rfc_put_dependencies(struct mtk_rfc *rfc)
{
	if (!IS_ERR_OR_NULL(rfc->phy))
		phy_put(rfc->primary->dev.parent, rfc->phy);
	if (rfc->psy)
		power_supply_put(rfc->psy);
	if (rfc->tcpc)
		put_device(&rfc->tcpc->dev);
	if (rfc->primary)
		put_device(&rfc->primary->dev);
	if (rfc->cp)
		put_device(&rfc->cp->dev);
}

static int rfc_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct mtk_rfc *rfc;
	const char *name;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;
	rfc = devm_kzalloc(dev, sizeof(*rfc), GFP_KERNEL);
	if (!rfc)
		return -ENOMEM;
	rfc->client = client;
	mutex_init(&rfc->lock);
	atomic_set(&rfc->generation, 0);
	atomic_set(&rfc->cable_generation, 0);
	INIT_WORK(&rfc->detach_work, rfc_detach_work);
	INIT_DELAYED_WORK(&rfc->limit_work, rfc_limit_work);
	i2c_set_clientdata(client, rfc);
	ret = rfc_parse_dt(rfc, &name);
	if (ret)
		return dev_err_probe(dev, ret, "invalid RFC adapter configuration\n");
	rfc->cp = get_charger_by_name("primary_dvchg");
	rfc->primary = get_charger_by_name("primary_chg");
	rfc->psy = power_supply_get_by_name("charger");
	rfc->tcpc = tcpc_dev_get_by_name("type_c_port0");
	if (!rfc->cp || !rfc->primary || !rfc->psy || !rfc->tcpc) {
		ret = -EPROBE_DEFER;
		goto put_dependencies;
	}
	rfc->phy = phy_get(rfc->primary->dev.parent, "usb2-phy");
	if (IS_ERR(rfc->phy)) {
		ret = PTR_ERR(rfc->phy);
		goto put_dependencies;
	}
	if (!device_link_add(dev, rfc->cp->dev.parent, DL_FLAG_AUTOREMOVE_CONSUMER) ||
	    !device_link_add(dev, rfc->primary->dev.parent, DL_FLAG_AUTOREMOVE_CONSUMER) ||
	    !device_link_add(dev, rfc->tcpc->dev.parent, DL_FLAG_AUTOREMOVE_CONSUMER)) {
		ret = -ENOMEM;
		goto put_dependencies;
	}
	ret = rfc_pinctrl(dev);
	if (ret)
		goto put_dependencies;
	rfc->ws = wakeup_source_register(dev, "rfc_adapter");
	if (!rfc->ws) {
		ret = -ENOMEM;
		goto put_dependencies;
	}
	rfc->adapter = adapter_device_register(name, dev, rfc, &rfc_ops, NULL);
	if (IS_ERR(rfc->adapter)) {
		ret = PTR_ERR(rfc->adapter);
		goto unregister_ws;
	}
	rfc->tcp_nb.notifier_call = rfc_tcp_notify;
	ret = register_tcp_dev_notifier(rfc->tcpc, &rfc->tcp_nb, TCP_NOTIFY_TYPE_ALL);
	if (ret)
		goto unregister_adapter;
	rfc->psy_nb.notifier_call = rfc_psy_notify;
	ret = power_supply_reg_notifier(&rfc->psy_nb);
	if (ret)
		goto unregister_tcp;
	dev_info(dev, "registered %s (RFC, gap CV %u mA)\n", name, rfc->igap_cv);
	return 0;

unregister_tcp:
	unregister_tcp_dev_notifier(rfc->tcpc, &rfc->tcp_nb, TCP_NOTIFY_TYPE_ALL);
unregister_adapter:
	mutex_lock(&rfc->lock);
	__pm_stay_awake(rfc->ws);
	rfc->stopping = true;
	rfc_release(rfc);
	__pm_relax(rfc->ws);
	mutex_unlock(&rfc->lock);
	cancel_work_sync(&rfc->detach_work);
	cancel_delayed_work_sync(&rfc->limit_work);
	adapter_device_unregister(rfc->adapter);
unregister_ws:
	wakeup_source_unregister(rfc->ws);
put_dependencies:
	rfc_put_dependencies(rfc);
	return dev_err_probe(dev, ret, "RFC adapter probe failed\n");
}

static void rfc_shutdown(struct i2c_client *client)
{
	struct mtk_rfc *rfc = i2c_get_clientdata(client);

	mutex_lock(&rfc->lock);
	__pm_stay_awake(rfc->ws);
	if (rfc->authenticated && !rfc_connected(rfc))
		rfc_reset(rfc);
	rfc->stopping = true;
	rfc_release(rfc);
	__pm_relax(rfc->ws);
	mutex_unlock(&rfc->lock);
}

static void rfc_remove(struct i2c_client *client)
{
	struct mtk_rfc *rfc = i2c_get_clientdata(client);

	rfc_shutdown(client);
	power_supply_unreg_notifier(&rfc->psy_nb);
	unregister_tcp_dev_notifier(rfc->tcpc, &rfc->tcp_nb, TCP_NOTIFY_TYPE_ALL);
	cancel_work_sync(&rfc->detach_work);
	cancel_delayed_work_sync(&rfc->limit_work);
	adapter_device_unregister(rfc->adapter);
	wakeup_source_unregister(rfc->ws);
	rfc_put_dependencies(rfc);
}

static int rfc_suspend(struct device *dev)
{
	struct mtk_rfc *rfc = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&rfc->lock);
	/* Do not suspend an adapter whose watchdog needs charging-loop service. */
	if (rfc->charging) {
		mutex_unlock(&rfc->lock);
		return -EBUSY;
	}
	__pm_stay_awake(rfc->ws);
	if (rfc->authenticated && !rfc_connected(rfc))
		rfc_reset(rfc);
	ret = rfc_release(rfc);
	if (!ret)
		rfc->suspended = true;
	__pm_relax(rfc->ws);
	mutex_unlock(&rfc->lock);
	return ret;
}

static int rfc_resume(struct device *dev)
{
	struct mtk_rfc *rfc = dev_get_drvdata(dev);

	mutex_lock(&rfc->lock);
	rfc->suspended = false;
	mutex_unlock(&rfc->lock);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(rfc_pm_ops, rfc_suspend, rfc_resume);

static const struct of_device_id rfc_of_match[] = {
	{ .compatible = "richtek,rfc_ta" },
	{ }
};
MODULE_DEVICE_TABLE(of, rfc_of_match);

static struct i2c_driver rfc_driver = {
	.driver = {
		.name = "mtk_rfc_adapter",
		.of_match_table = rfc_of_match,
		.pm = pm_sleep_ptr(&rfc_pm_ops),
	},
	.probe = rfc_probe,
	.remove = rfc_remove,
	.shutdown = rfc_shutdown,
};
module_i2c_driver(rfc_driver);

MODULE_DESCRIPTION("Transsion RFC charging adapter");
MODULE_LICENSE("GPL");
