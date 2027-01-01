// SPDX-License-Identifier: GPL-2.0-only
/* Samsung S6SY792 on-cell I2C touchscreen.
 * Protocol reference: Oplus sec_drivers_s6sy792, copyright 2018-2020 Oplus.
 *
 * The RMX3366 firmware uses the 16-byte coordinate event layout (16-bit x/y,
 * remaining-event count in byte 8) and the touch-hold status event for the
 * optical fingerprint sensor. Firmware images are either raw Samsung SIFT
 * images or wrapped in Oplus' signed 80-byte "FwUp" container; the container
 * is validated and unwrapped before the controller is put into flash mode so
 * a bad image can never strand the IC in its bootloader.
 */
#include <linux/cpufreq.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm_qos.h>
#include <linux/proc_fs.h>
#include <linux/regulator/consumer.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/sm8250_oplus_ofp.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/unaligned.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>

#include "samsung-s6sy792.h"

#define S6SY792_READ_ONE_EVENT 0x60
#define S6SY792_READ_ALL_EVENT 0x61
#define S6SY792_CLEAR_EVENT_STACK 0x62
#define S6SY792_READ_FIRMWARE_INTEGRITY 0x21
#define S6SY792_READ_BOOT_STATUS 0x55
#define S6SY792_READ_IMG_VERSION 0xa5
#define S6SY792_READ_CONFIG_VERSION 0xa4
#define S6SY792_CMD_SENSE_ON 0x10
#define S6SY792_CMD_SOFT_RESET 0x12
#define S6SY792_CMD_ENTER_FW_MODE 0x57
#define S6SY792_CMD_FLASH_ERASE 0xd8
#define S6SY792_CMD_FLASH_WRITE 0xd9
#define S6SY792_CMD_FLASH_PADDING 0xda
#define S6SY792_CMD_FLASH_READ_ADDR 0xd0
#define S6SY792_CMD_FLASH_READ_SIZE 0xd1
#define S6SY792_CMD_FLASH_READ_DATA 0xd2
#define S6SY792_CMD_TOUCHHOLD_SWITCH 0x43
#define S6SY792_CMD_GRIP_CONSTANT 0x42
#define S6SY792_CMD_GRIP_DIRECTION 0xad
#define S6SY792_CMD_WET_SWITCH 0x8b
#define S6SY792_CMD_GAME_MODE 0x45
#define S6SY792_CMD_REG_SMOOTH_LEVEL 0x96
#define S6SY792_CMD_REG_SENSITIVE_LEVEL 0x91
#define S6SY792_CMD_REG_STOP_LOCK_POINT 0x93
#define S6SY792_QUICK_LAUNCH_ENABLE 0x65
#define S6SY792_CMD_SET_POWER_MODE 0xe4

#define S6SY792_EVENT_SIZE 16
#define S6SY792_MAX_EVENTS 32
#define S6SY792_MAX_CONTACTS 10
#define S6SY792_RESET_DELAY_MS 70
#define S6SY792_I2C_BURST_MAX 256
#define S6SY792_FLASH_PAGE 512
#define S6SY792_FLASH_WAIT_RETRIES 100

#define S6SY792_EID_COORD 0
#define S6SY792_EID_STATUS 1
#define S6SY792_EID_GESTURE 2
#define S6SY792_STATUS_TYPE_ERR 1
#define S6SY792_STATUS_TYPE_INFO 2
#define S6SY792_STATUS_TYPE_VENDOR 7
#define S6SY792_ACK_BOOT_COMPLETE 0x00
#define S6SY792_STATUS_TOUCHHOLD 0x6b
#define S6SY792_ERR_QUEUE_FULL 0x01
#define S6SY792_ERR_ESD 0x02
#define S6SY792_STATUS_BOOT_MODE 0x10
#define S6SY792_STATUS_APP_MODE 0x20
#define S6SY792_TCHSTA_RELEASE 0
#define S6SY792_TCHSTA_PRESS 1
#define S6SY792_TCHSTA_MOVE 2

#define S6SY792_FW_HDR_SIGN 0x53494654 /* "SIFT" */
#define S6SY792_FW_CHUNK_SIGN 0x53434654 /* "SCFT" */
#define S6SY792_FWUP_MAGIC "FwUp"
#define S6SY792_FWUP_HDR_SIZE 80
#define S6SY792_FW_CHUNK_MAX 64

struct s6sy792_fw_header {
	__le32 signature;
	__le32 version;
	__le32 totalsize;
	__le32 checksum;
	__le32 img_ver;
	__le32 img_date;
	__le32 img_description;
	__le32 fw_ver;
	__le32 fw_date;
	__le32 fw_description;
	__le32 para_ver;
	__le32 para_date;
	__le32 para_description;
	__le32 num_chunk;
	__le32 reserved1;
	__le32 reserved2;
};

struct s6sy792_fw_chunk {
	__le32 signature;
	__le32 addr;
	__le32 size;
	__le32 reserved;
};

/* Touch-to-Render CPU boost and ColorOS /proc/touchpanel/ ABI. */
static struct s6sy792 *g_s6sy792;
static struct proc_dir_entry *g_tp_proc_dir;
static struct freq_qos_request s6sy792_tb_req[3];
static bool s6sy792_tb_ready;
static struct delayed_work s6sy792_tb_release_work;
static unsigned long s6sy792_tb_last_jiffies;

static const unsigned int s6sy792_tb_cpus[3] = { 0, 4, 7 };
static const s32 s6sy792_tb_freqs_normal[3] = { 1324800, 1555200, 1804800 };
static const s32 s6sy792_tb_freqs_game[3] = { 1555200, 1996800, 2380800 };

static u32 g_tp_game_switch = 1;
static u32 g_tp_smooth_level = 3;
static u32 g_tp_sensitive_level = 3;
static u32 g_tp_limit_enable;
static u32 g_tp_direction;
static u32 g_tp_double_tap;
static u32 g_tp_fp_enable = 1;
static u16 g_tp_last_x, g_tp_last_y;
static bool g_tp_fod_down;

static int s6sy792_do_write(struct s6sy792 *ts, const u8 *buf, size_t len)
{
	int ret;

	ret = i2c_master_send(ts->client, buf, len);
	return ret == len ? 0 : (ret < 0 ? ret : -EIO);
}

static int s6sy792_write_reg(struct s6sy792 *ts, u8 reg, const u8 *data, size_t len)
{
	u8 buf[8];
	u8 *payload = buf;
	int ret;

	if (len > sizeof(buf) - 1) {
		payload = kmalloc(1 + len, GFP_KERNEL);
		if (!payload)
			return -ENOMEM;
	}
	payload[0] = reg;
	if (len)
		memcpy(payload + 1, data, len);
	ret = s6sy792_do_write(ts, payload, len + 1);
	if (payload != buf)
		kfree(payload);
	return ret;
}

static int s6sy792_write_byte(struct s6sy792 *ts, u8 reg, u8 val)
{
	return s6sy792_write_reg(ts, reg, &val, 1);
}

static int s6sy792_read_block(struct s6sy792 *ts, u8 reg, u8 *buf, size_t len)
{
	struct i2c_msg msgs[2] = {
		{ .addr = ts->client->addr, .len = 1, .buf = &reg },
		{ .addr = ts->client->addr, .flags = I2C_M_RD, .len = len, .buf = buf },
	};
	int ret;

	if (!len)
		return -EINVAL;
	ret = i2c_transfer(ts->client->adapter, msgs, ARRAY_SIZE(msgs));
	return ret == ARRAY_SIZE(msgs) ? 0 : (ret < 0 ? ret : -EIO);
}

static int s6sy792_read_byte(struct s6sy792 *ts, u8 reg, u8 *val)
{
	return s6sy792_read_block(ts, reg, val, 1);
}

static void s6sy792_mdelay(unsigned int ms)
{
	if (ms < 20)
		usleep_range(ms * 1000, ms * 1000 + 100);
	else
		msleep(ms);
}

/* Touch-to-Render CPU boost, same profile as the S3908 driver. */
static void s6sy792_tb_init_once(void)
{
	int i;

	if (s6sy792_tb_ready)
		return;
	for (i = 0; i < ARRAY_SIZE(s6sy792_tb_cpus); i++) {
		struct cpufreq_policy *pol = cpufreq_cpu_get(s6sy792_tb_cpus[i]);

		if (pol) {
			freq_qos_add_request(&pol->constraints, &s6sy792_tb_req[i],
					     FREQ_QOS_MIN, FREQ_QOS_MIN_DEFAULT_VALUE);
			cpufreq_cpu_put(pol);
		}
	}
	s6sy792_tb_ready = true;
}

static void s6sy792_tb_release_fn(struct work_struct *work)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(s6sy792_tb_req); i++)
		if (s6sy792_tb_req[i].qos)
			freq_qos_update_request(&s6sy792_tb_req[i],
						FREQ_QOS_MIN_DEFAULT_VALUE);
}

static void s6sy792_tb_kick(void)
{
	unsigned long now = jiffies;
	const s32 *freqs = g_tp_game_switch ? s6sy792_tb_freqs_game :
					     s6sy792_tb_freqs_normal;
	unsigned int hold_ms = g_tp_game_switch ? 180 : (80 + g_tp_smooth_level * 20);
	int i;

	if (!s6sy792_tb_ready) {
		INIT_DELAYED_WORK(&s6sy792_tb_release_work, s6sy792_tb_release_fn);
		s6sy792_tb_init_once();
	}
	if (time_after(now, s6sy792_tb_last_jiffies + msecs_to_jiffies(40))) {
		s6sy792_tb_last_jiffies = now;
		for (i = 0; i < ARRAY_SIZE(s6sy792_tb_req); i++)
			if (s6sy792_tb_req[i].qos)
				freq_qos_update_request(&s6sy792_tb_req[i], freqs[i]);
	}
	mod_delayed_work(system_highpri_wq, &s6sy792_tb_release_work,
			 msecs_to_jiffies(hold_ms));
}

#define DEFINE_TP_PROC_U32(fname, var, reg_expr, val_expr) \
static int tp_##fname##_show(struct seq_file *m, void *v) \
{ \
	seq_printf(m, "%u\n", var); \
	return 0; \
} \
static int tp_##fname##_open(struct inode *inode, struct file *file) \
{ \
	return single_open(file, tp_##fname##_show, NULL); \
} \
static ssize_t tp_##fname##_write(struct file *file, const char __user *ubuf, \
				  size_t count, loff_t *ppos) \
{ \
	char kbuf[32]; \
	u32 val = 0; \
	u8 reg = (reg_expr); \
	struct s6sy792 *ts = READ_ONCE(g_s6sy792); \
	int ret; \
 \
	if (count >= sizeof(kbuf)) \
		return -EINVAL; \
	if (copy_from_user(kbuf, ubuf, count)) \
		return -EFAULT; \
	kbuf[count] = '\0'; \
	if (kstrtou32(strim(kbuf), 0, &val)) \
		return -EINVAL; \
	var = val; \
	if (reg && ts && !ts->stopping) { \
		mutex_lock(&ts->lock); \
		ret = s6sy792_write_byte(ts, reg, (val_expr) & 0xff); \
		mutex_unlock(&ts->lock); \
		if (ret) \
			return ret; \
	} \
	return count; \
} \
static const struct proc_ops tp_##fname##_fops = { \
	.proc_open = tp_##fname##_open, \
	.proc_read = seq_read, \
	.proc_write = tp_##fname##_write, \
	.proc_lseek = seq_lseek, \
	.proc_release = single_release, \
}

DEFINE_TP_PROC_U32(game_switch_enable, g_tp_game_switch,
		   S6SY792_CMD_GAME_MODE, val ? 1 : 0);
DEFINE_TP_PROC_U32(smooth_level, g_tp_smooth_level,
		   S6SY792_CMD_REG_SMOOTH_LEVEL, val);
DEFINE_TP_PROC_U32(oplus_tp_limit_enable, g_tp_limit_enable, 0, 0);

static int tp_oplus_tp_direction_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%u\n", g_tp_direction);
	return 0;
}
static int tp_oplus_tp_direction_open(struct inode *inode, struct file *file)
{
	return single_open(file, tp_oplus_tp_direction_show, NULL);
}
static ssize_t tp_oplus_tp_direction_write(struct file *file,
					   const char __user *ubuf,
					   size_t count, loff_t *ppos)
{
	char kbuf[32];
	struct s6sy792 *ts = READ_ONCE(g_s6sy792);
	u32 val = 0;
	int ret;

	if (count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, ubuf, count))
		return -EFAULT;
	kbuf[count] = '\0';
	if (kstrtou32(strim(kbuf), 0, &val) || val > 2)
		return -EINVAL;
	g_tp_direction = val;
	if (ts && !ts->stopping) {
		mutex_lock(&ts->lock);
		ret = s6sy792_write_byte(ts, S6SY792_CMD_GRIP_DIRECTION, val);
		/* Landscape grip zones and wet-mode tracking conflict in this FW. */
		if (!ret && val)
			ret = s6sy792_write_byte(ts, S6SY792_CMD_WET_SWITCH, 1);
		mutex_unlock(&ts->lock);
		if (ret)
			return ret;
	}
	s6sy792_grip_set_direction(ts, val);
	return count;
}
static const struct proc_ops tp_oplus_tp_direction_fops = {
	.proc_open = tp_oplus_tp_direction_open,
	.proc_read = seq_read,
	.proc_write = tp_oplus_tp_direction_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};
DEFINE_TP_PROC_U32(double_tap_enable, g_tp_double_tap, 0, 0);

static int tp_sensitive_level_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%u\n", g_tp_sensitive_level);
	return 0;
}
static int tp_sensitive_level_open(struct inode *inode, struct file *file)
{
	return single_open(file, tp_sensitive_level_show, NULL);
}
static ssize_t tp_sensitive_level_write(struct file *file,
					const char __user *ubuf,
					size_t count, loff_t *ppos)
{
	char kbuf[32];
	struct s6sy792 *ts = READ_ONCE(g_s6sy792);
	u8 buf[4] = { 0, 0, 0, 0 };
	u32 val = 0;
	int ret;

	if (count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, ubuf, count))
		return -EFAULT;
	kbuf[count] = '\0';
	if (kstrtou32(strim(kbuf), 0, &val))
		return -EINVAL;
	g_tp_sensitive_level = val;
	if (ts && !ts->stopping) {
		buf[3] = val;
		mutex_lock(&ts->lock);
		ret = s6sy792_write_reg(ts, S6SY792_CMD_REG_SENSITIVE_LEVEL, buf, sizeof(buf));
		mutex_unlock(&ts->lock);
		if (ret)
			return ret;
	}
	return count;
}
static const struct proc_ops tp_sensitive_level_fops = {
	.proc_open = tp_sensitive_level_open,
	.proc_read = seq_read,
	.proc_write = tp_sensitive_level_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int s6sy792_touchhold_set(struct s6sy792 *ts, bool enable)
{
	u8 val;
	int i, ret;

	for (i = 0; i < 10; i++) {
		ret = s6sy792_read_byte(ts, S6SY792_CMD_TOUCHHOLD_SWITCH, &val);
		if (ret)
			return ret;
		if (enable)
			val |= 0x01;
		else
			val &= ~0x01;
		ret = s6sy792_write_byte(ts, S6SY792_CMD_TOUCHHOLD_SWITCH, val);
		if (ret)
			return ret;
		s6sy792_mdelay(10);
		ret = s6sy792_read_byte(ts, S6SY792_CMD_TOUCHHOLD_SWITCH, &val);
		if (!ret && !!(val & 0x01) == enable)
			return 0;
	}
	return -ETIMEDOUT;
}

static int tp_fp_enable_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%u\n", g_tp_fp_enable);
	return 0;
}
static int tp_fp_enable_open(struct inode *inode, struct file *file)
{
	return single_open(file, tp_fp_enable_show, NULL);
}
static ssize_t tp_fp_enable_write(struct file *file,
				  const char __user *ubuf,
				  size_t count, loff_t *ppos)
{
	char kbuf[32];
	struct s6sy792 *ts = READ_ONCE(g_s6sy792);
	u32 val = 0;

	if (count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, ubuf, count))
		return -EFAULT;
	kbuf[count] = '\0';
	if (kstrtou32(strim(kbuf), 0, &val))
		return -EINVAL;
	g_tp_fp_enable = val;
	if (ts && !ts->stopping) {
		int ret;

		mutex_lock(&ts->lock);
		ret = s6sy792_touchhold_set(ts, val != 0);
		mutex_unlock(&ts->lock);
		if (ret)
			return ret;
	}
	return count;
}
static const struct proc_ops tp_fp_enable_fops = {
	.proc_open = tp_fp_enable_open,
	.proc_read = seq_read,
	.proc_write = tp_fp_enable_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int tp_coordinate_show(struct seq_file *m, void *v)
{
	seq_printf(m, "0,%u:%u,0:0,0:0,0:0,0:0,0:0\n", g_tp_last_x, g_tp_last_y);
	return 0;
}
static int tp_coordinate_open(struct inode *inode, struct file *file)
{
	return single_open(file, tp_coordinate_show, NULL);
}
static const struct proc_ops tp_coordinate_fops = {
	.proc_open = tp_coordinate_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static void s6sy792_tp_proc_init(void)
{
	if (g_tp_proc_dir)
		return;
	g_tp_proc_dir = proc_mkdir("touchpanel", NULL);
	if (!g_tp_proc_dir)
		return;
	proc_create("game_switch_enable", 0666, g_tp_proc_dir, &tp_game_switch_enable_fops);
	proc_create("smooth_level", 0666, g_tp_proc_dir, &tp_smooth_level_fops);
	proc_create("sensitive_level", 0666, g_tp_proc_dir, &tp_sensitive_level_fops);
	proc_create("oplus_tp_limit_enable", 0666, g_tp_proc_dir, &tp_oplus_tp_limit_enable_fops);
	proc_create("oplus_tp_direction", 0666, g_tp_proc_dir, &tp_oplus_tp_direction_fops);
	proc_create("double_tap_enable", 0666, g_tp_proc_dir, &tp_double_tap_enable_fops);
	proc_create("fp_enable", 0666, g_tp_proc_dir, &tp_fp_enable_fops);
	proc_create("coordinate", 0444, g_tp_proc_dir, &tp_coordinate_fops);
}

static void s6sy792_release_contacts(struct s6sy792 *ts)
{
	int id;

	if (!ts->input)
		return;
	for (id = 0; id < S6SY792_MAX_CONTACTS; id++) {
		input_mt_slot(ts->input, id);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
	}
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
}

static bool s6sy792_fod_area_valid(const struct s6sy792 *ts)
{
	return ts->fod_area[1] > ts->fod_area[0] &&
	       ts->fod_area[3] > ts->fod_area[2];
}

/* --- Event handling (16-byte RMX3366 layout) --- */
static int s6sy792_drain_events(struct s6sy792 *ts)
{
	struct {
		u8 eid;
		u8 type; /* shift of byte 0 */
		u8 id;   /* byte 1 */
		u8 data0;
	} first;
	u8 left;
	int ret;

	ret = s6sy792_read_block(ts, S6SY792_READ_ONE_EVENT, ts->event, S6SY792_EVENT_SIZE);
	if (ret)
		return ret;
	if (!ts->event[0])
		return -ENOENT;

	first.eid = ts->event[0] & 0x3;
	first.type = (ts->event[0] >> 2) & 0xf;
	first.id = ts->event[1];
	first.data0 = ts->event[2];

	if (first.eid == S6SY792_EID_STATUS) {
		/* Watchdog reset: firmware announces itself and needs SENSE ON. */
		if ((first.type == S6SY792_STATUS_TYPE_INFO ||
		     first.type == S6SY792_STATUS_TYPE_VENDOR) &&
		    first.id == S6SY792_ACK_BOOT_COMPLETE && first.data0 == 0x20) {
			ret = s6sy792_write_reg(ts, S6SY792_CMD_SENSE_ON, NULL, 0);
			dev_info(&ts->client->dev,
				 "firmware watchdog reset; sense-on ret=%d\n", ret);
			return -EAGAIN;
		}
		if (first.type == S6SY792_STATUS_TYPE_ERR &&
		    first.id == S6SY792_ERR_ESD)
			return -EIO;
		if (first.type == S6SY792_STATUS_TYPE_VENDOR &&
		    first.id == S6SY792_ERR_QUEUE_FULL) {
			s6sy792_release_contacts(ts);
			s6sy792_write_reg(ts, S6SY792_CLEAR_EVENT_STACK, NULL, 0);
			return -EAGAIN;
		}
		/* Touch-hold event carries the optical fingerprint state. */
		if (first.type == S6SY792_STATUS_TYPE_VENDOR &&
		    first.id == S6SY792_STATUS_TOUCHHOLD && g_tp_fp_enable &&
		    !s6sy792_fod_area_valid(ts)) {
			struct fp_underscreen_info fp_info = { 0 };
			bool down;
			u16 x, y;

			if (first.data0 != 0x01 && first.data0 != 0x00)
				return -EAGAIN;

			down = first.data0 == 0x01;
			x = ts->event[3] | ((ts->event[4] & 0xf0) << 4);
			y = ((ts->event[4] & 0x0f) << 8) | ts->event[5];
			fp_info.touch_state = down ? 1 : 0;
			fp_info.area_rate = down ? 50 : 0;
			fp_info.x = down ? x : g_tp_last_x;
			fp_info.y = down ? y : g_tp_last_y;
			g_tp_fod_down = down;
			opticalfp_irq_handler(&fp_info);
		}
		return -EAGAIN;
	}

	if (first.eid != S6SY792_EID_COORD)
		return -EAGAIN; /* gesture events are not handled yet */

	/* Overflow check only applies to coordinate events (byte 8). */
	left = ts->event[8] & 0x3f;
	if (left > S6SY792_MAX_EVENTS - 1) {
		s6sy792_release_contacts(ts);
		s6sy792_write_reg(ts, S6SY792_CLEAR_EVENT_STACK, NULL, 0);
		return -EAGAIN;
	}
	if (left)
		return s6sy792_read_block(ts, S6SY792_READ_ALL_EVENT,
					  (u8 *)ts->events,
					  left * S6SY792_EVENT_SIZE) ?: left;
	return 0;
}

static void s6sy792_report_events(struct s6sy792 *ts, unsigned int count)
{
	bool active[S6SY792_MAX_CONTACTS] = { false };
	unsigned int i;
	bool fod_area_valid = s6sy792_fod_area_valid(ts);
	bool fod_now = false;
	u16 fod_x = 0, fod_y = 0;
	struct s6sy792_grip_point points[S6SY792_MAX_CONTACTS] = { 0 };
	int obj_attention = 0;

	for (i = 0; i <= count; i++) {
		/* i == 0 is the predictive-read first event. */
		const u8 *e = i ? ts->events[i - 1] : ts->event;
		struct { u8 eid:2, tid:4, tchsta:2; } h;
		u16 x, y;
		int id;

		h.eid = e[0] & 0x3;
		if (h.eid != S6SY792_EID_COORD)
			continue;
		h.tid = (e[0] >> 2) & 0xf;
		h.tchsta = (e[0] >> 6) & 0x3;
		id = h.tid - 1;
		if (id < 0 || id >= S6SY792_MAX_CONTACTS)
			continue;
		if (h.tchsta != S6SY792_TCHSTA_PRESS && h.tchsta != S6SY792_TCHSTA_MOVE)
			continue;

		x = e[1] | (e[2] << 8);
		y = e[3] | (e[4] << 8);
		active[id] = true;
		points[id].x = x;
		points[id].y = y;
		points[id].status = 1; /* press/move: a real touch this frame */
		/* bytes 9-12 carry the press/error fields the grip judge uses;
		 * matches sec_get_touch_points(): tx_er takes yer (byte 12) and
		 * rx_er takes xer (byte 11), the naming is cross-wise vs the
		 * struct field order */
		points[id].tx_press = e[9] & 0x3f;
		points[id].rx_press = e[10] & 0x3f;
		points[id].rx_er = e[11];
		points[id].tx_er = e[12];
		obj_attention |= 1 << id;
	}

	/* curved-screen grip rejection may mask points or inject held ones */
	obj_attention = s6sy792_grip_handle(ts, obj_attention, points);

	for (i = 0; i < S6SY792_MAX_CONTACTS; i++) {
		bool report = ((obj_attention >> i) & 0x01) && points[i].status;

		if (!report && !active[i] && !((obj_attention >> i) & 0x01))
			continue;
		input_mt_slot(ts->input, i);
		if (report) {
			input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
			touchscreen_report_pos(ts->input, &ts->prop,
					       points[i].x, points[i].y, true);
			g_tp_last_x = points[i].x;
			g_tp_last_y = points[i].y;
			if (fod_area_valid && READ_ONCE(g_tp_fp_enable) &&
			    points[i].x >= ts->fod_area[0] &&
			    points[i].x <= ts->fod_area[1] &&
			    points[i].y >= ts->fod_area[2] &&
			    points[i].y <= ts->fod_area[3]) {
				fod_now = true;
				fod_x = points[i].x;
				fod_y = points[i].y;
			}
		} else {
			input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
			active[i] = false;
		}
	}
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
	s6sy792_tb_kick();

	if (fod_area_valid && fod_now != g_tp_fod_down) {
		struct fp_underscreen_info fp_info = {
			.touch_state = fod_now ? 1 : 0,
			.area_rate = fod_now ? 50 : 0,
			.x = fod_now ? fod_x : g_tp_last_x,
			.y = fod_now ? fod_y : g_tp_last_y,
		};

		g_tp_fod_down = fod_now;
		opticalfp_irq_handler(&fp_info);
	}
}

/* --- Firmware update --- */
static int s6sy792_wait_boot_complete(struct s6sy792 *ts)
{
	unsigned int retry;

	for (retry = 0; retry < S6SY792_FLASH_WAIT_RETRIES; retry++) {
		u8 ev[S6SY792_EVENT_SIZE] = { 0 };
		u8 type, id;
		int ret;

		ret = s6sy792_read_block(ts, S6SY792_READ_ONE_EVENT, ev, sizeof(ev));
		if (!ret && ev[0] && (ev[0] & 0x3) == S6SY792_EID_STATUS) {
			type = (ev[0] >> 2) & 0xf;
			id = ev[1];
			/* Accept both INFO and VENDOR_INFO boot-complete frames. */
			if ((type == S6SY792_STATUS_TYPE_INFO ||
			     type == S6SY792_STATUS_TYPE_VENDOR) &&
			    id == S6SY792_ACK_BOOT_COMPLETE)
				return 0;
		}
		s6sy792_mdelay(20);
	}
	return -ETIMEDOUT;
}

static u8 s6sy792_checksum8(const u8 *data, size_t len)
{
	u8 sum = 0;
	size_t i;

	for (i = 0; i < len; i++)
		sum += data[i];
	return sum;
}

static int s6sy792_flash_erase(struct s6sy792 *ts, u16 page_idx, u16 page_num)
{
	u8 cmd[6] = {
		S6SY792_CMD_FLASH_ERASE,
		page_idx >> 8, page_idx,
		page_num >> 8, page_num,
	};

	cmd[5] = s6sy792_checksum8(&cmd[1], 4);
	return s6sy792_do_write(ts, cmd, sizeof(cmd));
}

static int s6sy792_flash_write_page(struct s6sy792 *ts, u16 page_idx, const u8 *page)
{
	u8 *cmd;
	size_t len = 3 + S6SY792_FLASH_PAGE + 1;
	int ret;

	cmd = kmalloc(len, GFP_KERNEL);
	if (!cmd)
		return -ENOMEM;
	cmd[0] = S6SY792_CMD_FLASH_WRITE;
	cmd[1] = page_idx >> 8;
	cmd[2] = page_idx;
	memcpy(&cmd[3], page, S6SY792_FLASH_PAGE);
	cmd[3 + S6SY792_FLASH_PAGE] = s6sy792_checksum8(&cmd[1], 2 + S6SY792_FLASH_PAGE);
	ret = s6sy792_do_write(ts, cmd, len);
	kfree(cmd);
	return ret;
}

static int s6sy792_flash_write_page_limited(struct s6sy792 *ts, u16 page_idx,
					    const u8 *page)
{
	u8 copy[3 + S6SY792_FLASH_PAGE];
	int left = S6SY792_FLASH_PAGE + 3;
	int sent = 0;
	const int chunk_max = S6SY792_I2C_BURST_MAX - 1;
	int ret = 0;

	copy[0] = page_idx >> 8;
	copy[1] = page_idx;
	memcpy(&copy[2], page, S6SY792_FLASH_PAGE);
	copy[2 + S6SY792_FLASH_PAGE] = s6sy792_checksum8(copy, 2 + S6SY792_FLASH_PAGE);

	while (left > 0) {
		u8 cmd[S6SY792_I2C_BURST_MAX];
		int chunk = min(left, chunk_max);

		cmd[0] = sent ? S6SY792_CMD_FLASH_PADDING : S6SY792_CMD_FLASH_WRITE;
		memcpy(&cmd[1], &copy[sent], chunk);
		ret = s6sy792_do_write(ts, cmd, 1 + chunk);
		if (ret) {
			msleep(50);
			ret = s6sy792_do_write(ts, cmd, 1 + chunk);
			if (ret)
				return ret;
		}
		sent += chunk;
		left -= chunk;
	}
	return ret;
}

static int s6sy792_flash_write_region(struct s6sy792 *ts, u32 addr,
				      const u8 *data, u32 size)
{
	u32 page_start = addr / S6SY792_FLASH_PAGE;
	u32 page_end = (addr + size - 1) / S6SY792_FLASH_PAGE;
	u32 pages = page_end - page_start + 1;
	u32 page;
	size_t copy = size % S6SY792_FLASH_PAGE;
	u8 *buf;
	int ret;

	if (!size)
		return 0;
	buf = kmalloc(S6SY792_FLASH_PAGE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	ret = s6sy792_flash_erase(ts, page_start, pages);
	if (ret) {
		dev_err(&ts->client->dev, "flash erase failed: %d\n", ret);
		kfree(buf);
		return ret;
	}
	msleep(pages + 10);

	if (!copy)
		copy = S6SY792_FLASH_PAGE;
	for (page = pages - 1;; page--) {
		memset(buf, 0, S6SY792_FLASH_PAGE);
		memcpy(buf, data + page * S6SY792_FLASH_PAGE, copy);
		/* A 0xB2 bootloader accepts full-page writes; older ones need the
		 * byte-limited protocol.
		 */
		if (ts->boot_ver[0] == 0xb2)
			ret = s6sy792_flash_write_page(ts, page_start + page, buf);
		else
			ret = s6sy792_flash_write_page_limited(ts, page_start + page, buf);
		if (ret) {
			msleep(50);
			if (ts->boot_ver[0] == 0xb2)
				ret = s6sy792_flash_write_page(ts, page_start + page, buf);
			else
				ret = s6sy792_flash_write_page_limited(ts, page_start + page, buf);
			if (ret) {
				dev_err(&ts->client->dev,
					"flash write failed at page %u: %d\n",
					page_start + page, ret);
				break;
			}
		}
		copy = S6SY792_FLASH_PAGE;
		msleep(5);
		if (!page)
			break;
	}
	kfree(buf);
	return ret;
}

static int s6sy792_flash_read_region(struct s6sy792 *ts, u32 addr, u8 *data, u32 size)
{
	while (size) {
		u32 unit = min(size, (u32)(S6SY792_I2C_BURST_MAX - 1));
		u8 cmd[5] = {
			S6SY792_CMD_FLASH_READ_ADDR,
			addr >> 24, addr >> 16, addr >> 8, addr,
		};
		struct i2c_msg msgs[2] = { };
		u8 rsz[3];
		u8 rcmd = S6SY792_CMD_FLASH_READ_DATA;
		int ret;

		ret = s6sy792_do_write(ts, cmd, sizeof(cmd));
		if (ret)
			return ret;
		usleep_range(10, 20);
		rsz[0] = S6SY792_CMD_FLASH_READ_SIZE;
		rsz[1] = unit >> 8;
		rsz[2] = unit;
		ret = s6sy792_do_write(ts, rsz, sizeof(rsz));
		if (ret)
			return ret;
		usleep_range(10, 20);
		msgs[0].addr = ts->client->addr;
		msgs[0].len = 1;
		msgs[0].buf = &rcmd;
		msgs[1].addr = ts->client->addr;
		msgs[1].flags = I2C_M_RD;
		msgs[1].len = unit;
		msgs[1].buf = data;
		ret = i2c_transfer(ts->client->adapter, msgs, 2);
		if (ret != 2)
			return ret < 0 ? ret : -EIO;
		addr += unit;
		data += unit;
		size -= unit;
	}
	return 0;
}

static int s6sy792_enter_flash_mode(struct s6sy792 *ts)
{
	const u8 passwd[2] = { 0x55, 0xac };
	u8 status;
	int ret;

	ret = s6sy792_write_reg(ts, S6SY792_CMD_ENTER_FW_MODE, passwd, sizeof(passwd));
	s6sy792_mdelay(20);
	if (ret)
		return ret;
	gpiod_set_value_cansleep(ts->reset, 1); /* logical assert = physical low */
	msleep(10);
	gpiod_set_value_cansleep(ts->reset, 0);
	msleep(100);
	ret = s6sy792_read_byte(ts, S6SY792_READ_BOOT_STATUS, &status);
	if (ret)
		return ret;
	if (status != S6SY792_STATUS_BOOT_MODE) {
		dev_err(&ts->client->dev, "flash mode status %#x\n", status);
		return -EPROTO;
	}
	ret = s6sy792_read_block(ts, 0x52, ts->boot_ver, sizeof(ts->boot_ver));
	return ret;
}

static int s6sy792_chunk_update(struct s6sy792 *ts, u32 addr, const u8 *data, u32 size)
{
	u8 *rb;
	int ret;

	ret = s6sy792_flash_write_region(ts, addr, data, size);
	if (ret)
		return ret;
	rb = vzalloc(size);
	if (!rb)
		return -ENOMEM;
	ret = s6sy792_flash_read_region(ts, addr, rb, size);
	if (!ret && memcmp(data, rb, size))
		ret = -EIO;
	vfree(rb);
	return ret;
}

static void s6sy792_reset_hw(struct s6sy792 *ts);
static void s6sy792_restore_grip_config(struct s6sy792 *ts);

static int s6sy792_fw_update(struct s6sy792 *ts, const struct firmware *fw, bool force)
{
	const struct s6sy792_fw_header *hdr;
	const struct s6sy792_fw_chunk *chunk;
	const u8 *data, *limit;
	size_t size;
	u32 ic_img_ver = 0, ic_para_ver = 0, bin_img_ver, bin_para_ver;
	u8 buf[4], boot_status;
	unsigned int i;
	int ret;

	data = fw->data;
	size = fw->size;
	if (size >= S6SY792_FWUP_HDR_SIZE + sizeof(*hdr) &&
	    !memcmp(data, S6SY792_FWUP_MAGIC, 4)) {
		u32 payload = get_unaligned_le32(data + 12);

		if (payload < sizeof(*hdr) || payload > size - S6SY792_FWUP_HDR_SIZE) {
			dev_err(&ts->client->dev, "bad FwUp payload %u (image %zu)\n",
				payload, size);
			return -EINVAL;
		}
		dev_info(&ts->client->dev, "FwUp container: payload %u\n", payload);
		data += S6SY792_FWUP_HDR_SIZE;
		size = payload;
	}
	if (size < sizeof(*hdr))
		return -EINVAL;
	hdr = (const struct s6sy792_fw_header *)data;

	/* Fully validate the image before touching flash mode. */
	if (le32_to_cpu(hdr->signature) != S6SY792_FW_HDR_SIGN) {
		dev_err(&ts->client->dev, "firmware header error 0x%08x\n",
			le32_to_cpu(hdr->signature));
		return -EINVAL;
	}
	if (le32_to_cpu(hdr->num_chunk) > S6SY792_FW_CHUNK_MAX) {
		dev_err(&ts->client->dev, "too many chunks %u\n",
			le32_to_cpu(hdr->num_chunk));
		return -EINVAL;
	}
	limit = data + size;
	data += sizeof(*hdr);
	for (i = 0; i < le32_to_cpu(hdr->num_chunk); i++) {
		chunk = (const void *)data;
		if (data + sizeof(*chunk) > limit) {
			dev_err(&ts->client->dev, "chunk %d header out of bounds\n", i);
			return -EINVAL;
		}
		if (le32_to_cpu(chunk->signature) != S6SY792_FW_CHUNK_SIGN) {
			dev_err(&ts->client->dev, "chunk %d signature error\n", i);
			return -EINVAL;
		}
		data += sizeof(*chunk);
		if (le32_to_cpu(chunk->size) > (size_t)(limit - data)) {
			dev_err(&ts->client->dev, "chunk %d data out of bounds\n", i);
			return -EINVAL;
		}
		data += le32_to_cpu(chunk->size);
	}

	/* Stock compares the version bytes as big-endian values. */
	bin_img_ver = get_unaligned_be32((const u8 *)&hdr->img_ver);
	bin_para_ver = get_unaligned_be32((const u8 *)&hdr->para_ver);
	if (!s6sy792_read_block(ts, S6SY792_READ_IMG_VERSION, buf, 4))
		ic_img_ver = get_unaligned_be32(buf);
	if (!s6sy792_read_block(ts, S6SY792_READ_CONFIG_VERSION, buf, 4))
		ic_para_ver = get_unaligned_be32(buf);
	if (!s6sy792_read_byte(ts, S6SY792_READ_BOOT_STATUS, &boot_status) &&
	    boot_status == S6SY792_STATUS_BOOT_MODE) {
		force = true;
		dev_info(&ts->client->dev, "controller is in bootloader mode\n");
	}
	dev_info(&ts->client->dev,
		 "firmware versions: img 0x%08x/0x%08x para 0x%08x/0x%08x\n",
		 ic_img_ver, bin_img_ver, ic_para_ver, bin_para_ver);
	if (!force && ic_img_ver == bin_img_ver && ic_para_ver == bin_para_ver)
		return 0;

	ret = s6sy792_enter_flash_mode(ts);
	if (ret) {
		dev_err(&ts->client->dev, "cannot enter flash mode: %d\n", ret);
		return ret;
	}
	data = (const u8 *)hdr + sizeof(*hdr);
	for (i = 0; i < le32_to_cpu(hdr->num_chunk); i++) {
		u32 csize;

		chunk = (const void *)data;
		csize = le32_to_cpu(chunk->size);
		ret = s6sy792_chunk_update(ts, le32_to_cpu(chunk->addr),
					   data + sizeof(*chunk), csize);
		if (ret) {
			dev_err(&ts->client->dev, "chunk %d update failed: %d\n", i, ret);
			return ret;
		}
		data += sizeof(*chunk) + csize;
	}
	dev_info(&ts->client->dev, "firmware updated to img 0x%08x\n", bin_img_ver);
	return 1;
}

static u32 s6sy792_project_id(void)
{
	struct device_node *root = of_find_node_by_path("/");
	u32 proj = 0;

	if (root) {
		if (of_property_read_u32(root, "oplus,project-id", &proj))
			of_property_read_u32(root, "oplus,dtsi_no", &proj);
		of_node_put(root);
	}
	return proj;
}

static void s6sy792_fw_work(struct work_struct *work)
{
	struct s6sy792 *ts = container_of(work, struct s6sy792, fw_work);
	const struct firmware *fw = NULL;
	const char *dt_fw = NULL;
	char fw_fae[64], fw_std[64];
	u32 proj;
	int ret;

	mutex_lock(&ts->lock);
	if (ts->stopping)
		goto out;
	if (!of_property_read_string(ts->client->dev.of_node, "firmware-name", &dt_fw)) {
		ret = request_firmware_direct(&fw, dt_fw, &ts->client->dev);
	} else {
		proj = s6sy792_project_id();
		if (!proj) {
			dev_info(&ts->client->dev, "no firmware-name or project-id; skipping firmware check\n");
			goto out;
		}
		scnprintf(fw_fae, sizeof(fw_fae), "tp/%u/FW_S6SY792_SAMSUNG_FAE.bin", proj);
		scnprintf(fw_std, sizeof(fw_std), "tp/%u/FW_S6SY792_SAMSUNG.bin", proj);
		ret = request_firmware_direct(&fw, fw_fae, &ts->client->dev);
		if (ret)
			ret = request_firmware_direct(&fw, fw_std, &ts->client->dev);
	}
	if (ret) {
		dev_info(&ts->client->dev, "no touch firmware available (%d)\n", ret);
		goto out;
	}
	ret = s6sy792_fw_update(ts, fw, false);
	release_firmware(fw);
	if (ret > 0) {
		s6sy792_reset_hw(ts);
		s6sy792_touchhold_set(ts, READ_ONCE(g_tp_fp_enable) != 0);
	}
out:
	mutex_unlock(&ts->lock);
}

/* --- Interrupt / recovery --- */
static void s6sy792_reset_hw(struct s6sy792 *ts)
{
	gpiod_set_value_cansleep(ts->reset, 1);
	msleep(10);
	gpiod_set_value_cansleep(ts->reset, 0);
	msleep(S6SY792_RESET_DELAY_MS);
	s6sy792_wait_boot_complete(ts);
	s6sy792_write_reg(ts, S6SY792_CMD_SENSE_ON, NULL, 0);
	s6sy792_restore_grip_config(ts);
}

/*
 * The edge-rejection sensitivity and touch direction live in volatile FW
 * registers and are lost whenever the controller reboots (power-on, ESD
 * recovery, resume).  Reapply them, mirroring sec_reset() in the stock
 * oplus driver.  grip_para comes from DT ("sec_kernel_grip_para"); a value
 * of zero means "not configured" and leaves the firmware default alone.
 */
static void s6sy792_restore_grip_config(struct s6sy792 *ts)
{
	u8 grip_buf[2];
	u8 dir = g_tp_direction > 2 ? 0 : (u8)g_tp_direction;
	int ret;

	if (ts->kernel_grip_para) {
		grip_buf[0] = (ts->kernel_grip_para >> 8) & 0xff;
		grip_buf[1] = ts->kernel_grip_para & 0xff;
		ret = s6sy792_write_reg(ts, S6SY792_CMD_GRIP_CONSTANT, grip_buf,
					sizeof(grip_buf));
		if (ret)
			dev_warn(&ts->client->dev,
				 "set grip constant 0x%04x failed: %d\n",
				 ts->kernel_grip_para, ret);
	}

	ret = s6sy792_write_byte(ts, S6SY792_CMD_GRIP_DIRECTION, dir);
	if (ret)
		dev_warn(&ts->client->dev, "set grip direction %u failed: %d\n",
			 dir, ret);
	/* Landscape grip zones and wet-mode tracking conflict in this FW. */
	if (dir)
		s6sy792_write_byte(ts, S6SY792_CMD_WET_SWITCH, 1);
}

static void s6sy792_recover(struct work_struct *work)
{
	struct s6sy792 *ts = container_of(work, struct s6sy792, recover_work);

	mutex_lock(&ts->lock);
	if (ts->stopping)
		goto out;
	s6sy792_release_contacts(ts);
	s6sy792_reset_hw(ts);
	ts->irq_stopped = false;
	enable_irq(ts->client->irq);
out:
	mutex_unlock(&ts->lock);
}

static irqreturn_t s6sy792_irq(int irq, void *data)
{
	struct s6sy792 *ts = data;
	unsigned int count;
	int ret;

	mutex_lock(&ts->lock);
	if (ts->stopping)
		goto out;
	ret = s6sy792_drain_events(ts);
	if (ret == -EAGAIN || ret == -ENOENT)
		goto out;
	if (ret < 0)
		goto recover;
	count = (unsigned int)ret;
	s6sy792_report_events(ts, count);
	goto out;
recover:
	dev_warn_ratelimited(&ts->client->dev, "event error: %d\n", ret);
	disable_irq_nosync(ts->client->irq);
	ts->irq_stopped = true;
	if (!ts->stopping)
		schedule_work(&ts->recover_work);
out:
	mutex_unlock(&ts->lock);
	return IRQ_HANDLED;
}

/* --- Power --- */
static void s6sy792_power_off(void *data)
{
	struct s6sy792 *ts = data;

	gpiod_set_value_cansleep(ts->reset, 1);
	/* Stock S6SY792 powers up 1.8 V then 2.8 V and down in reverse. */
	regulator_disable(ts->supplies[0].consumer); /* vdd 2.8 V */
	msleep(4);
	regulator_disable(ts->supplies[1].consumer); /* vio 1.8 V */
}

static int s6sy792_power_on(struct s6sy792 *ts)
{
	int ret;

	/* 1.8 V I/O first, then 2.8 V, matching the stock power sequence. */
	ret = regulator_enable(ts->supplies[1].consumer);
	if (ret)
		return ret;
	msleep(1);
	ret = regulator_enable(ts->supplies[0].consumer);
	if (ret) {
		regulator_disable(ts->supplies[1].consumer);
		return ret;
	}
	s6sy792_reset_hw(ts);
	ret = s6sy792_touchhold_set(ts, READ_ONCE(g_tp_fp_enable) != 0);
	if (ret)
		dev_info(&ts->client->dev, "enable touchhold failed: %d\n", ret);
	return 0;
}

static int s6sy792_suspend(struct device *dev)
{
	struct s6sy792 *ts = dev_get_drvdata(dev);

	mutex_lock(&ts->lock);
	ts->stopping = true;
	mutex_unlock(&ts->lock);
	disable_irq(ts->client->irq);
	cancel_work_sync(&ts->fw_work);
	cancel_work_sync(&ts->recover_work);
	mutex_lock(&ts->lock);
	s6sy792_release_contacts(ts);
	gpiod_set_value_cansleep(ts->reset, 1);
	ts->suspended = true;
	mutex_unlock(&ts->lock);
	return 0;
}

static int s6sy792_resume(struct device *dev)
{
	struct s6sy792 *ts = dev_get_drvdata(dev);

	mutex_lock(&ts->lock);
	s6sy792_reset_hw(ts);
	s6sy792_touchhold_set(ts, READ_ONCE(g_tp_fp_enable) != 0);
	ts->suspended = false;
	ts->stopping = false;
	if (ts->irq_stopped) {
		ts->irq_stopped = false;
		enable_irq(ts->client->irq);
	}
	enable_irq(ts->client->irq);
	mutex_unlock(&ts->lock);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(s6sy792_pm_ops, s6sy792_suspend, s6sy792_resume);

/* --- Probe --- */
static int s6sy792_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct s6sy792 *ts;
	struct input_dev *input;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return dev_err_probe(dev, -EOPNOTSUPP, "I2C transfers unavailable\n");
	if (client->irq <= 0)
		return dev_err_probe(dev, -ENODEV, "touch IRQ missing\n");
	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;
	ts->client = client;
	of_property_read_u32_array(dev->of_node, "oplus,fod-area", ts->fod_area, 4);
	of_property_read_u32(dev->of_node, "sec_kernel_grip_para", &ts->kernel_grip_para);
	mutex_init(&ts->lock);
	INIT_WORK(&ts->fw_work, s6sy792_fw_work);
	INIT_WORK(&ts->recover_work, s6sy792_recover);
	i2c_set_clientdata(client, ts);
	ts->supplies[0].supply = "vdd";
	ts->supplies[1].supply = "vio";
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ts->supplies), ts->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "touch supplies\n");
	ts->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ts->reset))
		return dev_err_probe(dev, PTR_ERR(ts->reset), "reset GPIO\n");
	ret = s6sy792_power_on(ts);
	if (ret)
		return dev_err_probe(dev, ret, "power on\n");
	ret = devm_add_action_or_reset(dev, s6sy792_power_off, ts);
	if (ret)
		return ret;

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;
	input->name = "Samsung S6SY792";
	input->id.bustype = BUS_I2C;
	ts->max_x = 8640;
	ts->max_y = 19200;
	of_property_read_u32(dev->of_node, "touchscreen-size-x", &ts->max_x);
	of_property_read_u32(dev->of_node, "touchscreen-size-y", &ts->max_y);
	input_set_abs_params(input, ABS_MT_POSITION_X, 0, ts->max_x, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0, ts->max_y, 0, 0);
	touchscreen_parse_properties(input, true, &ts->prop);
	ret = input_mt_init_slots(input, S6SY792_MAX_CONTACTS,
				  INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (ret)
		return ret;
	ret = input_register_device(input);
	if (ret)
		return ret;
	ts->input = input;

	ret = devm_request_threaded_irq(dev, client->irq, NULL, s6sy792_irq,
					IRQF_ONESHOT, dev_name(dev), ts);
	if (ret)
		return dev_err_probe(dev, ret, "touch IRQ\n");

	WRITE_ONCE(g_s6sy792, ts);
	s6sy792_tp_proc_init();
	s6sy792_grip_init(ts, g_tp_proc_dir);

	/* Fire-and-forget firmware check; the IRQ already works while it runs. */
	schedule_work(&ts->fw_work);

	dev_info(dev, "S6SY792 ready: %ux%u, grip_para=%u\n",
		 ts->max_x, ts->max_y, ts->kernel_grip_para);
	return 0;
}

static void s6sy792_remove(struct i2c_client *client)
{
	struct s6sy792 *ts = i2c_get_clientdata(client);
	int i;

	s6sy792_grip_destroy(ts);
	if (g_tp_proc_dir) {
		proc_remove(g_tp_proc_dir);
		g_tp_proc_dir = NULL;
	}
	if (READ_ONCE(g_s6sy792) == ts)
		WRITE_ONCE(g_s6sy792, NULL);
	mutex_lock(&ts->lock);
	ts->stopping = true;
	mutex_unlock(&ts->lock);
	disable_irq(client->irq);
	cancel_work_sync(&ts->fw_work);
	cancel_work_sync(&ts->recover_work);
	if (s6sy792_tb_ready) {
		cancel_delayed_work_sync(&s6sy792_tb_release_work);
		for (i = 0; i < ARRAY_SIZE(s6sy792_tb_req); i++)
			if (freq_qos_request_active(&s6sy792_tb_req[i]))
				freq_qos_remove_request(&s6sy792_tb_req[i]);
		s6sy792_tb_ready = false;
	}
}

static const struct of_device_id s6sy792_of_match[] = {
	{ .compatible = "sec,s6sy792" },
	{ .compatible = "samsung,s6sy792" },
	{ }
};
MODULE_DEVICE_TABLE(of, s6sy792_of_match);

static struct i2c_driver s6sy792_driver = {
	.driver = {
		.name = "samsung-s6sy792",
		.of_match_table = s6sy792_of_match,
		.pm = pm_sleep_ptr(&s6sy792_pm_ops),
	},
	.probe = s6sy792_probe,
	.remove = s6sy792_remove,
};
module_i2c_driver(s6sy792_driver);
MODULE_DESCRIPTION("Samsung S6SY792 on-cell I2C touchscreen");
MODULE_LICENSE("GPL");
