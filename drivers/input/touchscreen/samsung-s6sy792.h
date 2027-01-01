/* SPDX-License-Identifier: GPL-2.0-only */
/* Samsung S6SY792 on-cell touchscreen: shared definitions between the
 * core I2C driver and the curved-screen grip rejection algorithm.
 */

#ifndef _SAMSUNG_S6SY792_H
#define _SAMSUNG_S6SY792_H

#include <linux/kernel.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/touchscreen.h>
#include <linux/gpio/consumer.h>
#include <linux/mutex.h>
#include <linux/pm_wakeup.h>
#include <linux/proc_fs.h>
#include <linux/regulator/consumer.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#define S6SY792_MAX_CONTACTS 10
#define S6SY792_EVENT_SIZE 16
#define S6SY792_MAX_EVENTS 32

/* Coordinate event payload fields the grip judge consumes (bytes 9-15 of
 * the 16-byte RMX3366 event layout).
 */
struct s6sy792_coord_event {
	u8 eid:2;       /* byte 0, bits 0-1 */
	u8 tid:4;       /* byte 0, bits 2-5 */
	u8 tchsta:2;    /* byte 0, bits 6-7 */
	u8 x_7_0;       /* byte 1 */
	u8 x_15_8;      /* byte 2 */
	u8 y_7_0;       /* byte 3 */
	u8 y_15_8;      /* byte 4 */
	u8 major;       /* byte 5 */
	u8 grip_height:4; /* byte 6 */
	u8 grip_width:4;
	u8 z:6;         /* byte 7 */
	u8 ttype_3_2:2;
	u8 left_event:6; /* byte 8 */
	u8 ttype_1_0:2;
	u8 ewx:6;       /* byte 9: edge width x (press magnitude long side) */
	u8 inner_flag_x:2;
	u8 ewy:6;       /* byte 10: edge width y (press magnitude short side) */
	u8 inner_flag_y:2;
	u8 xer;         /* byte 11 */
	u8 yer;         /* byte 12 */
} __packed;
_Static_assert(sizeof(struct s6sy792_coord_event) == 13, "coord event size");

/* grip side bit positions in grip_zone_area.grip_side */
enum s6sy792_grip_side {
	GRIP_SIDE_LONG,
	GRIP_SIDE_SHORT,
	GRIP_SIDE_LONG_CORNER,
	GRIP_SIDE_SHORT_CORNER,
};

/* touch direction; values match the FW grip-direction command (0xad) */
enum s6sy792_touch_dir {
	S6SY792_DIR_VERTICAL = 0,
	S6SY792_DIR_LANDSCAPE_90 = 1,
	S6SY792_DIR_LANDSCAPE_270 = 2,
};

struct s6sy792 {
	struct i2c_client *client;
	struct input_dev *input;
	struct touchscreen_properties prop;
	struct gpio_desc *reset;
	struct regulator_bulk_data supplies[2]; /* vdd (2.8 V), vio (1.8 V) */
	bool powered_down;
	bool suspended;
	bool stopping;
	bool irq_stopped;
	u8 boot_ver[2];
	u8 event[S6SY792_EVENT_SIZE];
	u8 events[S6SY792_MAX_EVENTS][S6SY792_EVENT_SIZE];
	struct mutex lock;
	struct work_struct fw_work;
	struct work_struct recover_work;
	u32 fod_area[4]; /* x_min, x_max, y_min, y_max; zero when unused */
	u32 kernel_grip_para;
	u32 max_x, max_y;
};

/* Per-touchpoint data the grip judge consumes; filled by the core driver
 * from each coordinate event, panel coordinates (x: 0..max_x-1,
 * y: 0..max_y-1).
 */
struct s6sy792_grip_point {
	u16 x, y;
	u8 tx_press; /* ewx (byte 9) */
	u8 rx_press; /* ewy (byte 10) */
	u8 tx_er;    /* yer (byte 12) */
	u8 rx_er;    /* xer (byte 11) */
	u8 status;   /* 1 = down/move this frame, 0 = absent (up) */
};

/* --- grip algorithm API (samsung-s6sy792-grip.c) --- */

#ifdef CONFIG_TOUCHSCREEN_SAMSUNG_S6SY792

int s6sy792_grip_init(struct s6sy792 *ts, struct proc_dir_entry *tp_dir);
void s6sy792_grip_destroy(struct s6sy792 *ts);
void s6sy792_grip_set_direction(struct s6sy792 *ts, u8 dir);
/* Filter the per-frame touch bitmap: returns the bitmap to report and may
 * rewrite points[] (make-up coordinates).  Must be called with the driver
 * lock held; points[] indexed by contact id.
 */
int s6sy792_grip_handle(struct s6sy792 *ts, int obj_attention,
			struct s6sy792_grip_point *points);

#else

static inline int s6sy792_grip_init(struct s6sy792 *ts,
				    struct proc_dir_entry *tp_dir)
{
	return 0;
}
static inline void s6sy792_grip_destroy(struct s6sy792 *ts) {}
static inline void s6sy792_grip_set_direction(struct s6sy792 *ts, u8 dir) {}
static inline int s6sy792_grip_handle(struct s6sy792 *ts, int obj_attention,
				      struct s6sy792_grip_point *points)
{
	return obj_attention;
}

#endif /* CONFIG_TOUCHSCREEN_SAMSUNG_S6SY792 */

#endif /* _SAMSUNG_S6SY792_H */
