// SPDX-License-Identifier: GPL-2.0-only
/*
 * Lenovo Y900 / TB522FU magnetic stylus charger and hall driver.
 *
 * Hardware:
 *   - ConvenientPower CPS8601 wireless charger at I2C 0x41 (QUPv3 SE11)
 *     GPIO127 = 5V boost enable, GPIO129 = TX enable, GPIO87 = INT (falling)
 *   - OCH1909 3D magnetic hall sensor at I2C 0x0c: GPIO54 (main), GPIO67 (aux)
 *
 * CPS8601 registers use a 16-bit big-endian register address and one-byte
 * I2C transfers; multi-byte register values are little-endian.
 *
 * The driver intentionally does not advertise WoWLAN or perform polling.
 * It initializes the OCH1909 magnetic thresholds over I2C, uses the three
 * GPIO interrupts (two hall inputs and the CPS8601 IRQ), parses the Lenovo
 * Qi ASK packets (0x84 / 0x85), and registers a standard device-scoped
 * power_supply only while a stylus is attached and has reported a real state
 * of charge.  power_supply_register/unregister then makes UPower add/remove
 * battery_tb522fu_stylus automatically.
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fwnode.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm.h>
#include <linux/power_supply.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#define TB522FU_PEN_PSY_NAME		"tb522fu_stylus"
#define TB522FU_PEN_MODEL		"Lenovo Stylus"
#define TB522FU_PEN_MANUFACTURER	"Lenovo"
#define TB522FU_PEN_DRIVER_NAME		"tb522fu_pen_charger"

/* OCH1909 3D Hall sensor register map (I2C 0x0c). */
#define OCH_REG_ID		0x00
#define OCH_REG_DATA_B		0x14
#define OCH_REG_CNTL1		0x20
#define OCH_REG_CNTL2		0x21
#define OCH_REG_TH1		0x26
#define OCH_REG_TH2		0x27
#define OCH_REG_SRST		0x30

/* CPS8601 register map (normal mode). */
#define CPS_REG_CHIP_ID		0x0000	/* 2B R, expects 0x8601 */
#define CPS_REG_FW_VER		0x0002	/* 2B R */
#define CPS_REG_IRQ_ENABLE	0x0005	/* 2B W, 0xffff enables all IRQs */
#define CPS_REG_IRQ_STATUS	0x0007	/* 2B R */
#define CPS_REG_IRQ_CLEAR	0x0009	/* 2B W, write status to clear */
#define CPS_REG_RX_FRAME	0x0040	/* RX frame + bytes */
#define CPS_REG_TX_VOLTAGE	0x0034	/* 2B R, mV */
#define CPS_REG_TX_CURRENT	0x0038	/* 2B R, mA */

#define CPS_IRQ_RX_FRAME	BIT(5)
#define CPS_IRQ_ERROR_MASK	0x1e00

#define CPS_MAX_FRAME		11

#define TB522FU_ATTACH_DEBOUNCE_MS	500
#define TB522FU_DETACH_DEBOUNCE_MS	50
#define TB522FU_NO_COUPLING_CURR_MA	30

/*
 * Runtime tunables (all visible under
 * /sys/module/tb522fu_pen_charger/parameters/).
 */
static unsigned int full_already_cutoff_sec = 3;
module_param(full_already_cutoff_sec, uint, 0644);
MODULE_PARM_DESC(full_already_cutoff_sec,
		 "Cut off TX after seeing SOC 100% on attach for this many seconds (default 3)");

static unsigned int recharge_interval_sec = 86400;
module_param(recharge_interval_sec, uint, 0644);
MODULE_PARM_DESC(recharge_interval_sec,
		 "Recharge/self-check interval while a full stylus stays attached (default 86400)");

static unsigned int low_current_ma = 35;
module_param(low_current_ma, uint, 0644);
MODULE_PARM_DESC(low_current_ma,
		 "Cut off TX when full and current stays below this value (default 35 mA)");

static unsigned int low_current_sec = 12;
module_param(low_current_sec, uint, 0644);
MODULE_PARM_DESC(low_current_sec,
		 "Low-current qualification time at full charge (default 12 s)");

static unsigned int cv_limit_sec = 180;
module_param(cv_limit_sec, uint, 0644);
MODULE_PARM_DESC(cv_limit_sec,
		 "Maximum constant-voltage/top-off time after SOC 100% (default 180 s)");

static unsigned int no_coupling_timeout_sec = 30;
module_param(no_coupling_timeout_sec, uint, 0644);
MODULE_PARM_DESC(no_coupling_timeout_sec,
		 "Cut off boost/TX if no Qi ASK frame is received after attach (default 30 s)");

static unsigned int max_charge_session_sec = 7200;
module_param(max_charge_session_sec, uint, 0644);
MODULE_PARM_DESC(max_charge_session_sec,
		 "Hard cap per continuous charge session in seconds (default 7200 s)");

/* ==================== OCH1909 Hall Sensor (I2C 0x0c) ==================== */

struct tb522fu_och1909 {
	struct i2c_client *client;
	s16 last_raw_b;
};

static int och_i2c_write(struct i2c_client *client, const u8 *buf, size_t len)
{
	struct i2c_msg msg = {
		.addr = client->addr,
		.flags = 0,
		.len = len,
		.buf = (u8 *)buf,
	};
	int ret = i2c_transfer(client->adapter, &msg, 1);

	return ret == 1 ? 0 : (ret < 0 ? ret : -EIO);
}

static int och_i2c_read(struct i2c_client *client, u8 reg, u8 *buf, size_t len)
{
	struct i2c_msg msgs[2] = {
		{
			.addr = client->addr,
			.flags = 0,
			.len = 1,
			.buf = &reg,
		},
		{
			.addr = client->addr,
			.flags = I2C_M_RD,
			.len = len,
			.buf = buf,
		},
	};
	int ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));

	return ret == ARRAY_SIZE(msgs) ? 0 : (ret < 0 ? ret : -EIO);
}

static int tb522fu_och_hw_init(struct tb522fu_och1909 *och)
{
	/* Stock Lenovo TB522FU magnetic threshold configuration for OCH1909. */
	static const u8 seq_reset[] = { OCH_REG_SRST, 0x01 };
	static const u8 seq_cntl1[] = { OCH_REG_CNTL1, 0x02, 0x60 };
	static const u8 seq_th1[]   = { OCH_REG_TH1, 0x05, 0x53, 0x01, 0xc6 };
	static const u8 seq_th2[]   = { OCH_REG_TH2, 0xf7, 0x20, 0xf8, 0xe6 };
	static const u8 seq_cntl2[] = { OCH_REG_CNTL2, 0x04 };
	u8 id[2] = { 0 }, raw[4] = { 0 };
	int ret;

	ret = och_i2c_write(och->client, seq_reset, sizeof(seq_reset));
	if (ret) {
		dev_err(&och->client->dev, "OCH1909 soft reset failed: %d\n", ret);
		return ret;
	}
	msleep(30);

	ret = och_i2c_read(och->client, OCH_REG_ID, id, sizeof(id));
	if (ret) {
		dev_err(&och->client->dev, "OCH1909 ID read failed: %d\n", ret);
		return ret;
	}
	if (id[1] != 0xc0)
		dev_warn(&och->client->dev, "OCH1909 unexpected ID %02x%02x\n",
			 id[0], id[1]);

	ret = och_i2c_write(och->client, seq_cntl1, sizeof(seq_cntl1));
	if (!ret)
		ret = och_i2c_write(och->client, seq_th1, sizeof(seq_th1));
	if (!ret)
		ret = och_i2c_write(och->client, seq_th2, sizeof(seq_th2));
	if (!ret)
		ret = och_i2c_write(och->client, seq_cntl2, sizeof(seq_cntl2));
	if (ret) {
		dev_err(&och->client->dev, "OCH1909 threshold config failed: %d\n", ret);
		return ret;
	}

	msleep(120);
	if (!och_i2c_read(och->client, OCH_REG_DATA_B, raw, sizeof(raw)))
		och->last_raw_b = (s16)((raw[2] << 8) | raw[3]);

	dev_info(&och->client->dev, "OCH1909 initialized (ID=%02x%02x raw_B=%d)\n",
		 id[0], id[1], och->last_raw_b);
	return 0;
}

static int tb522fu_och_probe(struct i2c_client *client)
{
	struct tb522fu_och1909 *och;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;

	och = devm_kzalloc(&client->dev, sizeof(*och), GFP_KERNEL);
	if (!och)
		return -ENOMEM;

	och->client = client;

	ret = tb522fu_och_hw_init(och);
	if (ret)
		return ret;

	i2c_set_clientdata(client, och);
	return 0;
}

static int tb522fu_och_resume(struct device *dev)
{
	struct tb522fu_och1909 *och = i2c_get_clientdata(to_i2c_client(dev));

	if (och)
		tb522fu_och_hw_init(och);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(tb522fu_och_pm_ops, NULL, tb522fu_och_resume);

static const struct of_device_id tb522fu_och_of_match[] = {
	{ .compatible = "lenovo,tb522fu-och1909" },
	{ }
};
MODULE_DEVICE_TABLE(of, tb522fu_och_of_match);

static struct i2c_driver tb522fu_och_driver = {
	.driver = {
		.name = "tb522fu-och1909",
		.of_match_table = tb522fu_och_of_match,
		.pm = pm_sleep_ptr(&tb522fu_och_pm_ops),
	},
	.probe = tb522fu_och_probe,
};

/* ==================== CPS8601 Qi Wireless TX (I2C 0x41) ==================== */

struct tb522fu_pen {
	struct i2c_client *client;
	struct i2c_client *hall_client;
	struct device *dev;

	/* Serializes I2C transfers. */
	struct mutex io_lock;
	/* Serializes the power/TX state machine and delayed work. */
	struct mutex op_lock;
	/* Serializes power_supply register/unregister. */
	struct mutex psy_lock;
	/* Protects the snapshot exported to power_supply get_property(). */
	spinlock_t state_lock;

	struct gpio_desc *boost_gpio;
	struct gpio_desc *tx_en_gpio;
	struct gpio_desc *hall_gpio[2];

	int hall_irq[2];
	int cps_irq;

	struct delayed_work state_work;
	struct delayed_work full_cutoff_work;
	struct delayed_work low_current_work;
	struct delayed_work cv_cutoff_work;
	struct delayed_work no_coupling_work;
	struct delayed_work session_cap_work;
	struct delayed_work recharge_work;
	struct work_struct psy_sync_work;

	struct power_supply *psy;
	struct power_supply_desc psy_desc;
	struct power_supply_config psy_cfg;

	bool removed;
	bool suspended;
	bool first_soc_this_session;
	bool started_at_full;
	bool full_cutoff_armed;
	bool cv_armed;
	bool low_check_armed;
	bool have_ask;

	/* State snapshot protected by state_lock. */
	bool attached;
	bool have_soc;
	int soc;
	bool tx_enabled;
	bool cutoff;
	u16 tx_mv;
	u16 tx_ma;
	int charging_status;
	int pen_type;
};

static int cps_read8(struct tb522fu_pen *pen, u16 reg, u8 *val)
{
	struct i2c_client *client = pen->client;
	u8 addr[2] = { reg >> 8, reg & 0xff };
	struct i2c_msg msgs[2] = {
		{
			.addr = client->addr,
			.flags = 0,
			.len = sizeof(addr),
			.buf = addr,
		},
		{
			.addr = client->addr,
			.flags = I2C_M_RD,
			.len = 1,
			.buf = val,
		},
	};
	int ret;

	mutex_lock(&pen->io_lock);
	ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));
	mutex_unlock(&pen->io_lock);

	if (ret < 0)
		return ret;
	return ret == ARRAY_SIZE(msgs) ? 0 : -EIO;
}

static int cps_write8(struct tb522fu_pen *pen, u16 reg, u8 val)
{
	struct i2c_client *client = pen->client;
	u8 buf[3] = { reg >> 8, reg & 0xff, val };
	int ret;

	mutex_lock(&pen->io_lock);
	ret = i2c_master_send(client, buf, sizeof(buf));
	mutex_unlock(&pen->io_lock);

	if (ret < 0)
		return ret;
	return ret == sizeof(buf) ? 0 : -EIO;
}

static int cps_read16(struct tb522fu_pen *pen, u16 reg, u16 *val)
{
	u8 lo = 0, hi = 0;
	int ret;

	ret = cps_read8(pen, reg, &lo);
	if (ret)
		return ret;
	ret = cps_read8(pen, reg + 1, &hi);
	if (ret)
		return ret;
	*val = lo | (hi << 8);
	return 0;
}

static int cps_write16(struct tb522fu_pen *pen, u16 reg, u16 val)
{
	int ret;

	ret = cps_write8(pen, reg, val & 0xff);
	if (ret)
		return ret;
	return cps_write8(pen, reg + 1, val >> 8);
}

static int cps_msg_len(u8 header)
{
	if (header < 0x20)
		return 0;
	if (header < 0x80)
		return (header >> 4) & 0x0f;
	if (header <= 0xdf)
		return ((header >> 3) & 0x1f) - 8;
	return ((header >> 2) & 0x3f) - 0x24;
}

static void tb522fu_pen_schedule_psy(struct tb522fu_pen *pen)
{
	if (!pen->removed)
		schedule_work(&pen->psy_sync_work);
}

static bool tb522fu_pen_hall_docked(struct tb522fu_pen *pen)
{
	int main_hall, aux_hall;

	/*
	 * Both hall lines are described as active-low in DT.  The logical
	 * value returned by gpiod is then 1 while the stylus is present.
	 * Use the OR so either wired hall signal can detect the docked pen;
	 * both are normally active together.
	 */
	main_hall = gpiod_get_value_cansleep(pen->hall_gpio[0]);
	aux_hall = gpiod_get_value_cansleep(pen->hall_gpio[1]);
	if (main_hall < 0 || aux_hall < 0) {
		dev_dbg(pen->dev, "hall read failed: main=%d aux=%d\n",
			main_hall, aux_hall);
		return false;
	}
	return main_hall > 0 || aux_hall > 0;
}

static void tb522fu_pen_cancel_session_timers_locked(struct tb522fu_pen *pen)
{
	cancel_delayed_work(&pen->full_cutoff_work);
	cancel_delayed_work(&pen->low_current_work);
	cancel_delayed_work(&pen->cv_cutoff_work);
	cancel_delayed_work(&pen->no_coupling_work);
	cancel_delayed_work(&pen->session_cap_work);
	pen->full_cutoff_armed = false;
	pen->cv_armed = false;
	pen->low_check_armed = false;
}

static void tb522fu_pen_hw_power_off_locked(struct tb522fu_pen *pen)
{
	gpiod_set_value_cansleep(pen->tx_en_gpio, 0);
	gpiod_set_value_cansleep(pen->boost_gpio, 0);

	spin_lock_irq(&pen->state_lock);
	pen->tx_enabled = false;
	pen->tx_mv = 0;
	pen->tx_ma = 0;
	spin_unlock_irq(&pen->state_lock);
}

static void tb522fu_pen_power_on_locked(struct tb522fu_pen *pen)
{
	u16 chip_id = 0, irq_status = 0;
	int ret, i;

	if (pen->removed || pen->suspended)
		return;

	gpiod_set_value_cansleep(pen->boost_gpio, 1);
	usleep_range(15000, 20000);
	gpiod_set_value_cansleep(pen->tx_en_gpio, 1);
	usleep_range(40000, 50000);

	/*
	 * The CPS8601 boots from its MTP after the boost rail comes up.
	 * Enable all interrupts and retry the chip-id probe briefly so a
	 * fast boot timing does not leave the interrupt controller masked.
	 */
	for (ret = -EIO, i = 0; i < 5; i++) {
		ret = cps_write16(pen, CPS_REG_IRQ_ENABLE, 0xffff);
		if (!ret)
			ret = cps_read16(pen, CPS_REG_CHIP_ID, &chip_id);
		if (!ret && chip_id == 0x8601)
			break;
		msleep(100);
	}
	if (ret) {
		dev_warn(pen->dev, "CPS8601 did not respond after power-on: %d\n",
			 ret);
	} else if (chip_id != 0x8601) {
		dev_warn(pen->dev, "unexpected CPS8601 chip id 0x%04x\n",
			 chip_id);
	} else {
		/* Clear any boot-up latched interrupt so falling-edge IRQ is armed. */
		if (!cps_read16(pen, CPS_REG_IRQ_STATUS, &irq_status) && irq_status)
			cps_write16(pen, CPS_REG_IRQ_CLEAR, irq_status);
		dev_dbg(pen->dev, "CPS8601 powered, chip id 0x%04x\n", chip_id);
	}

	pen->first_soc_this_session = true;
	pen->started_at_full = false;
	pen->full_cutoff_armed = false;
	pen->cv_armed = false;
	pen->low_check_armed = false;
	pen->have_ask = false;

	spin_lock_irq(&pen->state_lock);
	pen->tx_enabled = true;
	pen->cutoff = false;
	spin_unlock_irq(&pen->state_lock);

	if (no_coupling_timeout_sec)
		mod_delayed_work(system_wq, &pen->no_coupling_work,
				 secs_to_jiffies(no_coupling_timeout_sec));
	if (max_charge_session_sec)
		mod_delayed_work(system_wq, &pen->session_cap_work,
				 secs_to_jiffies(max_charge_session_sec));
}

static void tb522fu_pen_power_off_locked(struct tb522fu_pen *pen)
{
	tb522fu_pen_cancel_session_timers_locked(pen);
	tb522fu_pen_hw_power_off_locked(pen);

	spin_lock_irq(&pen->state_lock);
	pen->cutoff = false;
	spin_unlock_irq(&pen->state_lock);
}

static void tb522fu_pen_cutoff_locked(struct tb522fu_pen *pen,
				      const char *reason,
				      bool schedule_recharge)
{
	if (pen->removed)
		return;

	dev_info(pen->dev, "stylus TX cutoff: %s (soc=%d)%s\n", reason,
		 READ_ONCE(pen->soc),
		 READ_ONCE(pen->attached) ? ", keeping attached" : "");

	tb522fu_pen_cancel_session_timers_locked(pen);
	tb522fu_pen_hw_power_off_locked(pen);

	spin_lock_irq(&pen->state_lock);
	pen->cutoff = true;
	spin_unlock_irq(&pen->state_lock);

	if (schedule_recharge && READ_ONCE(pen->attached) &&
	    !pen->suspended && recharge_interval_sec)
		mod_delayed_work(system_wq, &pen->recharge_work,
				 secs_to_jiffies(recharge_interval_sec));

	tb522fu_pen_schedule_psy(pen);
}

static void tb522fu_pen_schedule_full_timers_locked(struct tb522fu_pen *pen)
{
	u16 cur_ma = 0, vpa_mv = 0;
	int ret;

	if (!READ_ONCE(pen->attached) || !READ_ONCE(pen->have_soc) ||
	    !READ_ONCE(pen->tx_enabled))
		return;

	if (READ_ONCE(pen->soc) < 100) {
		cancel_delayed_work(&pen->full_cutoff_work);
		cancel_delayed_work(&pen->low_current_work);
		cancel_delayed_work(&pen->cv_cutoff_work);
		pen->started_at_full = false;
		pen->full_cutoff_armed = false;
		pen->cv_armed = false;
		pen->low_check_armed = false;
		return;
	}

	/*
	 * Only arm the fast 3s cutoff once when the stylus was already at 100%
	 * upon docking.  Do not re-mod the delayed work on every subsequent
	 * ASK frame, or the timer would keep resetting and never fire.
	 */
	if (pen->started_at_full && !pen->full_cutoff_armed &&
	    full_already_cutoff_sec) {
		pen->full_cutoff_armed = true;
		mod_delayed_work(system_wq, &pen->full_cutoff_work,
				 secs_to_jiffies(full_already_cutoff_sec));
	}

	if (!pen->cv_armed && cv_limit_sec) {
		pen->cv_armed = true;
		mod_delayed_work(system_wq, &pen->cv_cutoff_work,
				 secs_to_jiffies(cv_limit_sec));
	}

	if (low_current_sec) {
		ret = cps_read16(pen, CPS_REG_TX_CURRENT, &cur_ma);
		if (!ret) {
			if (!cps_read16(pen, CPS_REG_TX_VOLTAGE, &vpa_mv)) {
				spin_lock_irq(&pen->state_lock);
				pen->tx_mv = vpa_mv;
				pen->tx_ma = cur_ma;
				spin_unlock_irq(&pen->state_lock);
			}
			if (cur_ma < low_current_ma) {
				if (!pen->low_check_armed) {
					pen->low_check_armed = true;
					mod_delayed_work(system_wq,
							 &pen->low_current_work,
							 secs_to_jiffies(low_current_sec));
				}
			} else if (pen->low_check_armed) {
				cancel_delayed_work(&pen->low_current_work);
				pen->low_check_armed = false;
			}
		}
	}
}

static void tb522fu_pen_update_soc_locked(struct tb522fu_pen *pen, int soc)
{
	if (soc < 0 || soc > 100)
		return;

	if (pen->first_soc_this_session) {
		pen->first_soc_this_session = false;
		pen->started_at_full = (soc >= 100);
	}

	spin_lock_irq(&pen->state_lock);
	pen->have_soc = true;
	pen->soc = soc;
	spin_unlock_irq(&pen->state_lock);

	tb522fu_pen_schedule_full_timers_locked(pen);
	tb522fu_pen_schedule_psy(pen);
}

static void tb522fu_pen_parse_ask_locked(struct tb522fu_pen *pen,
					 const u8 *frame, int total)
{
	u8 header;
	int soc = -1;
	bool cutoff = false;

	if (total < 2)
		return;

	if (!pen->have_ask) {
		pen->have_ask = true;
		cancel_delayed_work(&pen->no_coupling_work);
	}

	header = frame[0];

	if (header == 0x85) {
		/* 0x85: pen type, six MAC bytes, charging SOC (data[8]). */
		if (total >= 9) {
			pen->pen_type = frame[1];
			if (frame[8] <= 100)
				soc = frame[8];
		}
	} else if (header == 0x84) {
		switch (frame[1]) {
		case 0x01:
			/* MAC + SOC packet. */
			if (total >= 9 && frame[8] <= 100)
				soc = frame[8];
			break;
		case 0x02:
			/* Status, pen type, SOC packet. */
			if (total >= 5) {
				pen->charging_status = frame[2];
				pen->pen_type = frame[3];
				if (frame[4] <= 100)
					soc = frame[4];
			}
			break;
		case 0x03:
			/* 0x84/03: pen reports end of charge. */
			dev_info(pen->dev,
				 "ASK 0x84/03 charging_cmd=0x%02x\n",
				 total > 2 ? frame[2] : 0);
			cutoff = true;
			break;
		default:
			break;
		}
	}

	if (soc >= 0)
		tb522fu_pen_update_soc_locked(pen, soc);

	if (cutoff)
		tb522fu_pen_cutoff_locked(pen, "ASK 0x84/03", true);
}

static int tb522fu_pen_read_frame_locked(struct tb522fu_pen *pen, u8 *frame)
{
	u8 header = 0;
	int len, i, total;
	int ret;

	ret = cps_read8(pen, CPS_REG_RX_FRAME, &header);
	if (ret)
		return ret;

	len = cps_msg_len(header);
	if (len < 0)
		return -EINVAL;
	if (len > CPS_MAX_FRAME - 1)
		len = CPS_MAX_FRAME - 1;

	frame[0] = header;
	for (i = 1; i <= len; i++) {
		ret = cps_read8(pen, CPS_REG_RX_FRAME + i, &frame[i]);
		if (ret)
			return ret;
	}
	total = len + 1;
	return total;
}

static irqreturn_t tb522fu_pen_cps_irq_thread(int irq, void *data)
{
	struct tb522fu_pen *pen = data;
	u16 status = 0, vpa_mv = 0, ipa_ma = 0;
	u8 frame[CPS_MAX_FRAME];
	int total;
	int ret;

	mutex_lock(&pen->op_lock);
	if (pen->removed || pen->suspended || !READ_ONCE(pen->attached) ||
	    !READ_ONCE(pen->tx_enabled)) {
		mutex_unlock(&pen->op_lock);
		return IRQ_HANDLED;
	}

	/* Read status and acknowledge the bits we handled. */
	ret = cps_read16(pen, CPS_REG_IRQ_STATUS, &status);
	if (ret) {
		dev_dbg(pen->dev, "IRQ status read failed: %d\n", ret);
		mutex_unlock(&pen->op_lock);
		return IRQ_HANDLED;
	}
	if (status) {
		ret = cps_write16(pen, CPS_REG_IRQ_CLEAR, status);
		if (ret)
			dev_dbg(pen->dev, "IRQ ACK failed: %d\n", ret);
	}

	if (!cps_read16(pen, CPS_REG_TX_VOLTAGE, &vpa_mv) &&
	    !cps_read16(pen, CPS_REG_TX_CURRENT, &ipa_ma)) {
		spin_lock_irq(&pen->state_lock);
		pen->tx_mv = vpa_mv;
		pen->tx_ma = ipa_ma;
		spin_unlock_irq(&pen->state_lock);
	}

	if (status & CPS_IRQ_RX_FRAME) {
		total = tb522fu_pen_read_frame_locked(pen, frame);
		if (total > 0)
			tb522fu_pen_parse_ask_locked(pen, frame, total);
		else if (total < 0)
			dev_dbg(pen->dev, "RX frame read failed: %d\n", total);
	}

	if ((status & CPS_IRQ_ERROR_MASK) && READ_ONCE(pen->tx_enabled))
		tb522fu_pen_cutoff_locked(pen, "INT_FLAG & 0x1e00",
					  READ_ONCE(pen->soc) >= 100);

	mutex_unlock(&pen->op_lock);
	return IRQ_HANDLED;
}

static irqreturn_t tb522fu_pen_hall_irq_thread(int irq, void *data)
{
	struct tb522fu_pen *pen = data;
	unsigned int delay_ms;

	if (!pen->removed && !pen->suspended) {
		delay_ms = tb522fu_pen_hall_docked(pen) ?
			   TB522FU_ATTACH_DEBOUNCE_MS :
			   TB522FU_DETACH_DEBOUNCE_MS;
		mod_delayed_work(system_wq, &pen->state_work,
				 msecs_to_jiffies(delay_ms));
	}
	return IRQ_HANDLED;
}

static void tb522fu_pen_state_work(struct work_struct *work)
{
	struct tb522fu_pen *pen = container_of(to_delayed_work(work),
					       struct tb522fu_pen, state_work);
	bool docked;
	bool was_attached;

	mutex_lock(&pen->op_lock);
	if (pen->removed || pen->suspended) {
		mutex_unlock(&pen->op_lock);
		return;
	}

	docked = tb522fu_pen_hall_docked(pen);
	was_attached = READ_ONCE(pen->attached);
	if (docked == was_attached) {
		/*
		 * Resume path: if the stylus remained docked across suspend and
		 * was still charging (not cut off at full), restart TX cleanly.
		 */
		if (docked && !READ_ONCE(pen->tx_enabled) &&
		    !READ_ONCE(pen->cutoff)) {
			tb522fu_pen_power_on_locked(pen);
			tb522fu_pen_schedule_psy(pen);
		} else if (docked && READ_ONCE(pen->cutoff) &&
			   recharge_interval_sec &&
			   !delayed_work_pending(&pen->recharge_work)) {
			mod_delayed_work(system_wq, &pen->recharge_work,
					 secs_to_jiffies(recharge_interval_sec));
		}
		mutex_unlock(&pen->op_lock);
		return;
	}

	if (docked) {
		dev_info(pen->dev, "stylus attached\n");
		spin_lock_irq(&pen->state_lock);
		pen->attached = true;
		pen->have_soc = false;
		pen->soc = 0;
		pen->charging_status = 0;
		pen->cutoff = false;
		spin_unlock_irq(&pen->state_lock);
		tb522fu_pen_cancel_session_timers_locked(pen);
		cancel_delayed_work(&pen->recharge_work);
		tb522fu_pen_power_on_locked(pen);
		tb522fu_pen_schedule_psy(pen);
	} else {
		dev_info(pen->dev, "stylus detached\n");
		spin_lock_irq(&pen->state_lock);
		pen->attached = false;
		pen->have_soc = false;
		pen->soc = 0;
		pen->tx_enabled = false;
		pen->cutoff = false;
		pen->tx_mv = 0;
		pen->tx_ma = 0;
		spin_unlock_irq(&pen->state_lock);
		cancel_delayed_work(&pen->recharge_work);
		tb522fu_pen_power_off_locked(pen);
		tb522fu_pen_schedule_psy(pen);
	}
	mutex_unlock(&pen->op_lock);
}

static void tb522fu_pen_full_cutoff_work(struct work_struct *work)
{
	struct tb522fu_pen *pen = container_of(to_delayed_work(work),
					       struct tb522fu_pen,
					       full_cutoff_work);

	mutex_lock(&pen->op_lock);
	if (!pen->removed && !pen->suspended && READ_ONCE(pen->attached) &&
	    READ_ONCE(pen->have_soc) && READ_ONCE(pen->soc) >= 100 &&
	    READ_ONCE(pen->tx_enabled))
		tb522fu_pen_cutoff_locked(pen, "full_already_cutoff", true);
	mutex_unlock(&pen->op_lock);
}

static void tb522fu_pen_low_current_work(struct work_struct *work)
{
	struct tb522fu_pen *pen = container_of(to_delayed_work(work),
					       struct tb522fu_pen,
					       low_current_work);
	u16 cur_ma = 0;
	int ret;

	mutex_lock(&pen->op_lock);
	if (!pen->removed && !pen->suspended && READ_ONCE(pen->attached) &&
	    READ_ONCE(pen->have_soc) && READ_ONCE(pen->soc) >= 100 &&
	    READ_ONCE(pen->tx_enabled)) {
		ret = cps_read16(pen, CPS_REG_TX_CURRENT, &cur_ma);
		if (!ret && cur_ma < low_current_ma) {
			tb522fu_pen_cutoff_locked(pen, "low_current", true);
		} else {
			pen->low_check_armed = false;
			if (!ret)
				dev_dbg(pen->dev,
					"low-current check skipped: %u mA >= %u mA\n",
					cur_ma, low_current_ma);
		}
	}
	mutex_unlock(&pen->op_lock);
}

static void tb522fu_pen_cv_cutoff_work(struct work_struct *work)
{
	struct tb522fu_pen *pen = container_of(to_delayed_work(work),
					       struct tb522fu_pen,
					       cv_cutoff_work);

	mutex_lock(&pen->op_lock);
	if (!pen->removed && !pen->suspended && READ_ONCE(pen->attached) &&
	    pen->cv_armed && READ_ONCE(pen->tx_enabled))
		tb522fu_pen_cutoff_locked(pen, "cv_limit", true);
	mutex_unlock(&pen->op_lock);
}

static void tb522fu_pen_no_coupling_work(struct work_struct *work)
{
	struct tb522fu_pen *pen = container_of(to_delayed_work(work),
					       struct tb522fu_pen,
					       no_coupling_work);
	u16 cur_ma = 0;
	int ret;

	mutex_lock(&pen->op_lock);
	if (!pen->removed && !pen->suspended && READ_ONCE(pen->attached) &&
	    READ_ONCE(pen->tx_enabled) && !pen->have_ask) {
		ret = cps_read16(pen, CPS_REG_TX_CURRENT, &cur_ma);
		if (ret || cur_ma < TB522FU_NO_COUPLING_CURR_MA)
			tb522fu_pen_cutoff_locked(pen, "no_coupling_timeout",
						  false);
	}
	mutex_unlock(&pen->op_lock);
}

static void tb522fu_pen_session_cap_work(struct work_struct *work)
{
	struct tb522fu_pen *pen = container_of(to_delayed_work(work),
					       struct tb522fu_pen,
					       session_cap_work);

	mutex_lock(&pen->op_lock);
	if (!pen->removed && !pen->suspended && READ_ONCE(pen->attached) &&
	    READ_ONCE(pen->tx_enabled))
		tb522fu_pen_cutoff_locked(pen, "session_cap", true);
	mutex_unlock(&pen->op_lock);
}

static void tb522fu_pen_recharge_work(struct work_struct *work)
{
	struct tb522fu_pen *pen = container_of(to_delayed_work(work),
					       struct tb522fu_pen,
					       recharge_work);

	mutex_lock(&pen->op_lock);
	if (pen->removed || pen->suspended || !READ_ONCE(pen->attached) ||
	    READ_ONCE(pen->tx_enabled)) {
		mutex_unlock(&pen->op_lock);
		return;
	}

	dev_info(pen->dev, "stylus periodic recharge/self-check\n");
	spin_lock_irq(&pen->state_lock);
	pen->cutoff = false;
	spin_unlock_irq(&pen->state_lock);
	tb522fu_pen_power_on_locked(pen);
	tb522fu_pen_schedule_psy(pen);
	mutex_unlock(&pen->op_lock);
}

static void tb522fu_pen_psy_sync_work(struct work_struct *work)
{
	struct tb522fu_pen *pen = container_of(work, struct tb522fu_pen,
					       psy_sync_work);
	bool attached, have_soc;
	int ret;

	mutex_lock(&pen->psy_lock);
	if (pen->removed) {
		if (pen->psy) {
			power_supply_unregister(pen->psy);
			pen->psy = NULL;
		}
		mutex_unlock(&pen->psy_lock);
		return;
	}

	spin_lock_irq(&pen->state_lock);
	attached = pen->attached;
	have_soc = pen->have_soc;
	spin_unlock_irq(&pen->state_lock);

	if (attached && have_soc) {
		if (!pen->psy) {
			pen->psy = power_supply_register(pen->dev,
							 &pen->psy_desc,
							 &pen->psy_cfg);
			if (IS_ERR(pen->psy)) {
				ret = PTR_ERR(pen->psy);
				pen->psy = NULL;
				dev_err(pen->dev,
					"power_supply_register failed: %d\n", ret);
			} else {
				dev_info(pen->dev,
					 "registered UPower supply %s (soc=%d%%)\n",
					 TB522FU_PEN_PSY_NAME,
					 READ_ONCE(pen->soc));
			}
		} else {
			power_supply_changed(pen->psy);
		}
	} else if (pen->psy) {
		dev_info(pen->dev, "unregistering UPower supply %s\n",
			 TB522FU_PEN_PSY_NAME);
		power_supply_unregister(pen->psy);
		pen->psy = NULL;
	}
	mutex_unlock(&pen->psy_lock);
}

static int tb522fu_pen_get_property(struct power_supply *psy,
				    enum power_supply_property psp,
				    union power_supply_propval *val)
{
	struct tb522fu_pen *pen = power_supply_get_drvdata(psy);
	bool attached, have_soc, tx_enabled, cutoff;
	u16 tx_mv, tx_ma;
	int soc;

	spin_lock_irq(&pen->state_lock);
	attached = pen->attached;
	have_soc = pen->have_soc;
	soc = pen->soc;
	tx_enabled = pen->tx_enabled;
	cutoff = pen->cutoff;
	tx_mv = pen->tx_mv;
	tx_ma = pen->tx_ma;
	spin_unlock_irq(&pen->state_lock);

	switch (psp) {
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = attached ? 1 : 0;
		break;
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = tx_enabled ? 1 : 0;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		val->intval = have_soc ? soc : 0;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = (int)tx_mv * 1000;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = (int)tx_ma * 1000;
		break;
	case POWER_SUPPLY_PROP_SCOPE:
		val->intval = POWER_SUPPLY_SCOPE_DEVICE;
		break;
	case POWER_SUPPLY_PROP_STATUS:
		if (have_soc && soc >= 100)
			val->intval = POWER_SUPPLY_STATUS_FULL;
		else if (tx_enabled && !cutoff)
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		else
			val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		break;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = TB522FU_PEN_MODEL;
		break;
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = TB522FU_PEN_MANUFACTURER;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static const enum power_supply_property tb522fu_pen_props[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_SCOPE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_MANUFACTURER,
};

static void tb522fu_pen_put_hall_client(void *data)
{
	struct i2c_client *hall_client = data;

	put_device(&hall_client->dev);
}

static int tb522fu_pen_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct tb522fu_pen *pen;
	struct device_node *hall_np;
	struct i2c_client *hall_client;
	struct fwnode_handle *hall_fwnode;
	int i, ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;

	hall_np = of_parse_phandle(dev->of_node, "lenovo,hall-sensor", 0);
	if (!hall_np)
		return dev_err_probe(dev, -EINVAL,
				     "missing lenovo,hall-sensor phandle\n");

	/* Ensure the OCH1909 I2C driver has initialized thresholds first. */
	hall_client = of_find_i2c_device_by_node(hall_np);
	if (!hall_client) {
		of_node_put(hall_np);
		return -EPROBE_DEFER;
	}
	if (!i2c_get_clientdata(hall_client)) {
		put_device(&hall_client->dev);
		of_node_put(hall_np);
		return -EPROBE_DEFER;
	}

	ret = devm_add_action_or_reset(dev, tb522fu_pen_put_hall_client,
				       hall_client);
	if (ret) {
		of_node_put(hall_np);
		return ret;
	}

	pen = devm_kzalloc(dev, sizeof(*pen), GFP_KERNEL);
	if (!pen) {
		of_node_put(hall_np);
		return -ENOMEM;
	}

	pen->client = client;
	pen->hall_client = hall_client;
	pen->dev = dev;
	i2c_set_clientdata(client, pen);

	mutex_init(&pen->io_lock);
	mutex_init(&pen->op_lock);
	mutex_init(&pen->psy_lock);
	spin_lock_init(&pen->state_lock);

	pen->boost_gpio = devm_gpiod_get(dev, "boost", GPIOD_OUT_LOW);
	if (IS_ERR(pen->boost_gpio)) {
		of_node_put(hall_np);
		return dev_err_probe(dev, PTR_ERR(pen->boost_gpio),
				     "failed to get boost GPIO\n");
	}

	pen->tx_en_gpio = devm_gpiod_get(dev, "tx-en", GPIOD_OUT_LOW);
	if (IS_ERR(pen->tx_en_gpio)) {
		of_node_put(hall_np);
		return dev_err_probe(dev, PTR_ERR(pen->tx_en_gpio),
				     "failed to get tx-en GPIO\n");
	}

	hall_fwnode = of_fwnode_handle(hall_np);
	for (i = 0; i < 2; i++) {
		pen->hall_gpio[i] = devm_fwnode_gpiod_get_index(dev, hall_fwnode,
								"hall", i,
								GPIOD_IN,
								"tb522fu-hall");
		if (IS_ERR(pen->hall_gpio[i])) {
			ret = PTR_ERR(pen->hall_gpio[i]);
			of_node_put(hall_np);
			return dev_err_probe(dev, ret,
					     "failed to get hall GPIO %d\n", i);
		}
	}
	of_node_put(hall_np);

	pen->cps_irq = client->irq;
	if (pen->cps_irq <= 0)
		return dev_err_probe(dev, -EINVAL, "missing CPS8601 IRQ\n");

	for (i = 0; i < 2; i++) {
		pen->hall_irq[i] = gpiod_to_irq(pen->hall_gpio[i]);
		if (pen->hall_irq[i] < 0)
			return dev_err_probe(dev, pen->hall_irq[i],
					     "failed to map hall IRQ %d\n", i);
	}

	INIT_DELAYED_WORK(&pen->state_work, tb522fu_pen_state_work);
	INIT_DELAYED_WORK(&pen->full_cutoff_work, tb522fu_pen_full_cutoff_work);
	INIT_DELAYED_WORK(&pen->low_current_work,
			  tb522fu_pen_low_current_work);
	INIT_DELAYED_WORK(&pen->cv_cutoff_work, tb522fu_pen_cv_cutoff_work);
	INIT_DELAYED_WORK(&pen->no_coupling_work, tb522fu_pen_no_coupling_work);
	INIT_DELAYED_WORK(&pen->session_cap_work, tb522fu_pen_session_cap_work);
	INIT_DELAYED_WORK(&pen->recharge_work, tb522fu_pen_recharge_work);
	INIT_WORK(&pen->psy_sync_work, tb522fu_pen_psy_sync_work);

	pen->psy_desc.name = TB522FU_PEN_PSY_NAME;
	pen->psy_desc.type = POWER_SUPPLY_TYPE_BATTERY;
	pen->psy_desc.properties = tb522fu_pen_props;
	pen->psy_desc.num_properties = ARRAY_SIZE(tb522fu_pen_props);
	pen->psy_desc.get_property = tb522fu_pen_get_property;
	pen->psy_desc.no_thermal = true;
	pen->psy_cfg.fwnode = dev_fwnode(dev);
	pen->psy_cfg.drv_data = pen;
	pen->psy_cfg.no_wakeup_source = true;

	for (i = 0; i < 2; i++) {
		const char *irq_name = i ? "tb522fu-hall1" : "tb522fu-hall0";

		ret = devm_request_threaded_irq(dev, pen->hall_irq[i], NULL,
						tb522fu_pen_hall_irq_thread,
						IRQF_ONESHOT |
						IRQF_TRIGGER_RISING |
						IRQF_TRIGGER_FALLING,
						irq_name, pen);
		if (ret)
			return dev_err_probe(dev, ret,
					     "failed to request hall IRQ %d\n", i);
	}

	ret = devm_request_threaded_irq(dev, pen->cps_irq, NULL,
					tb522fu_pen_cps_irq_thread,
					IRQF_ONESHOT | IRQF_TRIGGER_FALLING,
					dev_name(dev), pen);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request CPS8601 IRQ\n");

	/* Cold boot: the stylus may already be attached; evaluate immediately. */
	mod_delayed_work(system_wq, &pen->state_work, 0);

	dev_info(dev, "TB522FU stylus charger ready (OCH1909 + hall GPIOs, CPS8601 IRQ %d)\n",
		 pen->cps_irq);
	return 0;
}

static void tb522fu_pen_remove(struct i2c_client *client)
{
	struct tb522fu_pen *pen = i2c_get_clientdata(client);

	pen->removed = true;
	disable_irq(pen->cps_irq);
	disable_irq(pen->hall_irq[0]);
	disable_irq(pen->hall_irq[1]);
	cancel_delayed_work_sync(&pen->state_work);
	cancel_delayed_work_sync(&pen->full_cutoff_work);
	cancel_delayed_work_sync(&pen->low_current_work);
	cancel_delayed_work_sync(&pen->cv_cutoff_work);
	cancel_delayed_work_sync(&pen->no_coupling_work);
	cancel_delayed_work_sync(&pen->session_cap_work);
	cancel_delayed_work_sync(&pen->recharge_work);
	cancel_work_sync(&pen->psy_sync_work);

	mutex_lock(&pen->op_lock);
	tb522fu_pen_power_off_locked(pen);
	mutex_unlock(&pen->op_lock);

	mutex_lock(&pen->psy_lock);
	if (pen->psy) {
		power_supply_unregister(pen->psy);
		pen->psy = NULL;
	}
	mutex_unlock(&pen->psy_lock);

	mutex_destroy(&pen->psy_lock);
	mutex_destroy(&pen->op_lock);
	mutex_destroy(&pen->io_lock);
}

static void tb522fu_pen_shutdown(struct i2c_client *client)
{
	struct tb522fu_pen *pen = i2c_get_clientdata(client);

	pen->removed = true;
	cancel_delayed_work_sync(&pen->state_work);
	cancel_delayed_work_sync(&pen->full_cutoff_work);
	cancel_delayed_work_sync(&pen->low_current_work);
	cancel_delayed_work_sync(&pen->cv_cutoff_work);
	cancel_delayed_work_sync(&pen->no_coupling_work);
	cancel_delayed_work_sync(&pen->session_cap_work);
	cancel_delayed_work_sync(&pen->recharge_work);

	mutex_lock(&pen->op_lock);
	tb522fu_pen_hw_power_off_locked(pen);
	mutex_unlock(&pen->op_lock);
}

static int tb522fu_pen_suspend(struct device *dev)
{
	struct tb522fu_pen *pen = i2c_get_clientdata(to_i2c_client(dev));

	mutex_lock(&pen->op_lock);
	pen->suspended = true;
	mutex_unlock(&pen->op_lock);

	cancel_delayed_work_sync(&pen->state_work);
	cancel_delayed_work_sync(&pen->full_cutoff_work);
	cancel_delayed_work_sync(&pen->low_current_work);
	cancel_delayed_work_sync(&pen->cv_cutoff_work);
	cancel_delayed_work_sync(&pen->no_coupling_work);
	cancel_delayed_work_sync(&pen->session_cap_work);
	cancel_delayed_work_sync(&pen->recharge_work);

	mutex_lock(&pen->op_lock);
	tb522fu_pen_cancel_session_timers_locked(pen);
	tb522fu_pen_hw_power_off_locked(pen);
	mutex_unlock(&pen->op_lock);

	return 0;
}

static int tb522fu_pen_resume(struct device *dev)
{
	struct tb522fu_pen *pen = i2c_get_clientdata(to_i2c_client(dev));

	mutex_lock(&pen->op_lock);
	pen->suspended = false;
	mutex_unlock(&pen->op_lock);

	mod_delayed_work(system_wq, &pen->state_work,
			 msecs_to_jiffies(TB522FU_ATTACH_DEBOUNCE_MS));
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(tb522fu_pen_pm_ops,
				tb522fu_pen_suspend, tb522fu_pen_resume);

static const struct of_device_id tb522fu_pen_of_match[] = {
	{ .compatible = "lenovo,tb522fu-cps8601" },
	{ }
};
MODULE_DEVICE_TABLE(of, tb522fu_pen_of_match);

static const struct i2c_device_id tb522fu_pen_id[] = {
	{ "tb522fu_pen_charger", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, tb522fu_pen_id);

static struct i2c_driver tb522fu_pen_driver = {
	.driver = {
		.name = TB522FU_PEN_DRIVER_NAME,
		.of_match_table = tb522fu_pen_of_match,
		.pm = pm_sleep_ptr(&tb522fu_pen_pm_ops),
	},
	.probe = tb522fu_pen_probe,
	.remove = tb522fu_pen_remove,
	.shutdown = tb522fu_pen_shutdown,
	.id_table = tb522fu_pen_id,
};

static int __init tb522fu_pen_charger_init(void)
{
	int ret;

	ret = i2c_add_driver(&tb522fu_och_driver);
	if (ret)
		return ret;

	ret = i2c_add_driver(&tb522fu_pen_driver);
	if (ret) {
		i2c_del_driver(&tb522fu_och_driver);
		return ret;
	}

	return 0;
}

static void __exit tb522fu_pen_charger_exit(void)
{
	i2c_del_driver(&tb522fu_pen_driver);
	i2c_del_driver(&tb522fu_och_driver);
}

module_init(tb522fu_pen_charger_init);
module_exit(tb522fu_pen_charger_exit);

MODULE_AUTHOR("Y900 porting");
MODULE_DESCRIPTION("Lenovo TB522FU magnetic stylus OCH1909 + CPS8601 charger and UPower supply");
MODULE_LICENSE("GPL");
