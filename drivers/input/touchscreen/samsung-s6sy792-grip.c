// SPDX-License-Identifier: GPL-2.0-only
/*
 * Kernel-side curved-screen grip rejection for the Samsung S6SY792.
 * Algorithm ported from the stock Oplus touchpanel_prevention.c
 * (copyright 2018-2020 Oplus), trimmed to the curved-screen path used by
 * the rivena panel: large-area palm/edge-finger rejection with make-up
 * point filtering and delayed touch-up reporting.  Zones, thresholds and
 * timing all come from the DT node ("prevention,*" properties); the
 * feature stays disabled unless "prevention,curved_screen" is present.
 */
#include <linux/device.h>
#include <linux/delay.h>
#include <linux/hrtimer.h>
#include <linux/input/mt.h>
#include <linux/kfifo.h>
#include <linux/minmax.h>
#include <linux/of.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include "samsung-s6sy792.h"

#define POINT_DIFF_CNT 10
#define GRIP_TAG_SIZE 32
#define MAKEUP_REAL_POINT 0xff
#define GRIP_BIT_MASK 0x3ff

enum large_judge_status {
	JUDGE_LARGE_CONTINUE,
	JUDGE_LARGE_TIMEOUT,
	JUDGE_LARGE_OK,
};

enum large_reject_type {
	TYPE_REJECT_NONE,
	TYPE_REJECT_HOLD,
	TYPE_REJECT_DONE,
};

/* finger classification from tx/rx press and error-ratio fields */
enum large_finger_status {
	TYPE_NORMAL_FINGER,
	TYPE_HOLD_FINGER,
	TYPE_EDGE_FINGER,
	TYPE_PALM_SHORT_SIZE,
	TYPE_PALM_LONG_SIZE,
	TYPE_SMALL_PALM_CORNER,
	TYPE_PALM_CORNER,
	TYPE_LARGE_PALM_CORNER,
};

enum large_point_status {
	UP_POINT,
	DOWN_POINT,
	DOWN_POINT_NEED_MAKEUP,
};

/* grip_disable_level bits; only LARGE (this algorithm) is implemented,
 * ELI/UP2CANCEL were not ported.
 */
enum grip_disable_level_bit {
	GRIP_DISABLE_LARGE,
};

struct grip_zone_area {
	struct list_head area_list;
	u16 start_x, start_y;
	u16 x_width, y_width;
	u16 exit_thd;
	u16 exit_tx_er, exit_rx_er;
	u16 support_dir;
	u16 grip_side;
	char name[GRIP_TAG_SIZE];
};

struct grip_point_info {
	u16 x, y;
	u8 tx_press, rx_press;
	u8 tx_er, rx_er;
	s64 time_ms;
};

struct coord_buffer {
	u16 x, y;
	u16 weight;
};

/* per-side thresholds for the curved-screen shape judge */
struct curved_judge_para {
	u16 large_palm_thd_1;
	u16 large_palm_thd_2;
	u16 edge_finger_thd;
	u16 hold_finger_thd;
	u16 normal_finger_thd_1;
	u16 normal_finger_thd_2;
	u16 normal_finger_thd_3;
	u16 palm_thd_1;
	u16 palm_thd_2;
	u16 small_palm_thd_1;
	u16 small_palm_thd_2;
};

struct s6sy792_grip {
	bool enabled;
	u16 max_x, max_y;
	u8 touch_dir;
	u8 grip_disable_level;

	/* the make-up/delayed-up logic consults the dead zone list on
	 * touch-up; rivena ships zero-width dead zones but the knob stays */
	struct list_head dead_zone_list;
	struct list_head large_zone_list;

	struct grip_point_info first_point[S6SY792_MAX_CONTACTS];
	struct grip_point_info latest_points[S6SY792_MAX_CONTACTS][POINT_DIFF_CNT];
	bool sync_up_makeup[S6SY792_MAX_CONTACTS];
	bool dead_out_status[S6SY792_MAX_CONTACTS];
	u16 frame_cnt[S6SY792_MAX_CONTACTS];
	int obj_prev_bit;
	u16 coord_filter_cnt;
	struct coord_buffer *coord_buf;
	bool large_out_status[S6SY792_MAX_CONTACTS];
	u8 large_reject[S6SY792_MAX_CONTACTS];
	u8 large_finger_status[S6SY792_MAX_CONTACTS];
	u8 large_point_status[S6SY792_MAX_CONTACTS];
	u8 makeup_cnt[S6SY792_MAX_CONTACTS];
	u16 large_detect_time_ms;
	s64 lastest_down_time_ms;
	s64 down_delta_time_ms;
	bool point_unmoved[S6SY792_MAX_CONTACTS];
	/* last-frame press/error values per id, exposed via proc for tuning */
	u8 cur_tx_press[S6SY792_MAX_CONTACTS];
	u8 cur_rx_press[S6SY792_MAX_CONTACTS];
	u8 cur_tx_er[S6SY792_MAX_CONTACTS];
	u8 cur_rx_er[S6SY792_MAX_CONTACTS];
	u8 condition_frame_limit;
	unsigned long condition_updelay_ms;
	struct kfifo up_fifo;
	struct hrtimer grip_up_timer[S6SY792_MAX_CONTACTS];
	bool grip_hold_status[S6SY792_MAX_CONTACTS];
	struct work_struct grip_up_work;
	struct workqueue_struct *grip_up_wq;
	u8 record_total_cnt;

	struct curved_judge_para long_side_para;
	struct curved_judge_para short_side_para;
	/* ver, hor, exit_thd, exit_tx_er, exit_rx_er */
	u16 curved_large_width[5];

	struct mutex grip_mutex;
	struct s6sy792 *ts;
};

static struct s6sy792_grip *g_grip;

/* --- make-up point filter (ported) --- */

static void grip_init_filter(struct s6sy792_grip *grip, u8 index, u16 x, u16 y)
{
	int i;
	int cnt = grip->coord_filter_cnt;
	struct coord_buffer *buf = &grip->coord_buf[cnt * index];
	struct grip_point_info *latest = grip->latest_points[index];

	for (i = 0; i < cnt; i++) {
		buf[i].x = x;
		buf[i].y = y;
	}
	for (i = 0; i < POINT_DIFF_CNT; i++) {
		latest[i].x = x;
		latest[i].y = y;
	}
}

static void grip_record_latest(struct s6sy792_grip *grip, u8 index, u16 x, u16 y)
{
	int in;
	struct grip_point_info *latest = grip->latest_points[index];

	if (x == latest[POINT_DIFF_CNT - 1].x && y == latest[POINT_DIFF_CNT - 1].y)
		return;

	for (in = 0; in < POINT_DIFF_CNT - 1; in++) {
		latest[in].x = latest[in + 1].x;
		latest[in].y = latest[in + 1].y;
	}
	latest[POINT_DIFF_CNT - 1].x = x;
	latest[POINT_DIFF_CNT - 1].y = y;
}

static void grip_filter_push(struct s6sy792_grip *grip, u8 index, u16 x, u16 y)
{
	int i;
	int cnt = grip->coord_filter_cnt;
	struct coord_buffer *buf = &grip->coord_buf[cnt * index];

	if (cnt < 2)
		return;

	for (i = 0; i < cnt - 1; i++) {
		buf[i].x = buf[i + 1].x;
		buf[i].y = buf[i + 1].y;
	}
	buf[cnt - 1].x = x;
	buf[cnt - 1].y = y;
}

/* weighted average of the filter window; weights come from DT */
static void grip_get_filtered(struct s6sy792_grip *grip, u8 index, u16 *x, u16 *y)
{
	int i;
	int cnt = grip->coord_filter_cnt;
	u32 total_x = 0, total_y = 0, total_weight = 0;
	struct coord_buffer *buf = &grip->coord_buf[cnt * index];

	for (i = 0; i < cnt; i++) {
		total_x += (u32)buf[i].x * buf[i].weight;
		total_y += (u32)buf[i].y * buf[i].weight;
		total_weight += buf[i].weight;
	}
	if (total_weight) {
		*x = total_x / total_weight;
		*y = total_y / total_weight;
	}
}

/* one make-up frame: output the filtered position while pushing the raw
 * point into the filter history, as the stock algorithm does */
static void grip_makeup_point(struct s6sy792_grip *grip, u8 index,
			      struct s6sy792_grip_point *p)
{
	u16 raw_x = p->x, raw_y = p->y;
	u16 fx = p->x, fy = p->y;

	grip_get_filtered(grip, index, &fx, &fy);
	p->x = fx;
	p->y = fy;
	grip_filter_push(grip, index, raw_x, raw_y);
	grip->makeup_cnt[index]++;
}

/* --- zone judges (ported) --- */

static bool dead_grip_judged(struct s6sy792_grip *grip, u16 x, u16 y)
{
	struct grip_zone_area *grip_area;

	list_for_each_entry(grip_area, &grip->dead_zone_list, area_list) {
		if ((grip_area->support_dir >> grip->touch_dir) & 0x01) {
			if (x <= grip_area->start_x + grip_area->x_width &&
			    x >= grip_area->start_x &&
			    y <= grip_area->start_y + grip_area->y_width &&
			    y >= grip_area->start_y)
				return false;
		}
	}

	return true;
}

/* judge if the touch left the large reject zones */
static bool large_area_judged_curved(struct s6sy792_grip *grip,
				     u16 *grip_side,
				     const struct s6sy792_grip_point *points,
				     int index)
{
	u16 thd = 0, tx_er_thd = 0, rx_er_thd = 0;
	bool is_exit = true;
	struct grip_zone_area *grip_area;
	const struct s6sy792_grip_point *cur_p = &points[index];
	struct curved_judge_para *lp = &grip->long_side_para;
	struct curved_judge_para *sp = &grip->short_side_para;

	list_for_each_entry(grip_area, &grip->large_zone_list, area_list) {
		if ((grip_area->support_dir >> grip->touch_dir) & 0x01) {
			if (cur_p->x <= grip_area->start_x + grip_area->x_width &&
			    cur_p->x >= grip_area->start_x &&
			    cur_p->y <= grip_area->start_y + grip_area->y_width &&
			    cur_p->y >= grip_area->start_y) {
				*grip_side |= grip_area->grip_side;
				is_exit = false;
			}

			if (grip->first_point[index].x <= grip_area->start_x + grip_area->x_width &&
			    grip->first_point[index].x >= grip_area->start_x &&
			    grip->first_point[index].y <= grip_area->start_y + grip_area->y_width &&
			    grip->first_point[index].y >= grip_area->start_y) {
				thd = grip_area->exit_thd;
				tx_er_thd = grip_area->exit_tx_er;
				rx_er_thd = grip_area->exit_rx_er;
			}
		}
	}

	/* after a reject decision, moving further than exit_thd frees the finger */
	if (!is_exit && TYPE_REJECT_DONE == grip->large_reject[index] && thd) {
		if (abs(grip->first_point[index].x - cur_p->x) > thd ||
		    abs(grip->first_point[index].y - cur_p->y) > thd)
			is_exit = true;
	}

	/* palm spanning both sides: press fields decide whether to keep rejecting */
	if (is_exit && TYPE_REJECT_DONE == grip->large_reject[index] &&
	    grip->large_finger_status[index] >= TYPE_PALM_SHORT_SIZE) {
		if (cur_p->tx_er >= tx_er_thd || cur_p->rx_er >= rx_er_thd)
			is_exit = false;

		if (cur_p->tx_press == 0 && grip->first_point[index].tx_press != 0) {
			if (cur_p->rx_er <= lp->normal_finger_thd_2 &&
			    cur_p->rx_press < lp->large_palm_thd_1)
				is_exit = true;
		}

		if (cur_p->rx_press == 0 && grip->first_point[index].rx_press != 0) {
			if (cur_p->tx_er <= sp->normal_finger_thd_2 &&
			    cur_p->tx_press < sp->large_palm_thd_1)
				is_exit = true;
		}
	}

	return is_exit;
}

/* curved-screen shape judge: classify the finger from press/error fields */
static enum large_judge_status large_shape_judged_curved(
	struct s6sy792_grip *grip, u16 side,
	const struct s6sy792_grip_point *points, int index)
{
	const struct s6sy792_grip_point *cur_p = &points[index];
	struct curved_judge_para *lp = &grip->long_side_para;
	struct curved_judge_para *sp = &grip->short_side_para;
	enum large_judge_status judge_status = JUDGE_LARGE_CONTINUE;
	s64 delta_time_ms = ktime_to_ms(ktime_get()) -
			    grip->first_point[index].time_ms;

	if (((side >> GRIP_SIDE_LONG) & 0x01) || ((side >> GRIP_SIDE_SHORT) & 0x01)) {
		if (delta_time_ms <= grip->large_detect_time_ms) {
			if ((side >> GRIP_SIDE_LONG) & 0x01) {
				if (cur_p->tx_press == 0) { /* long side */
					if (cur_p->rx_press >= lp->large_palm_thd_1 ||
					    (cur_p->rx_er >= lp->large_palm_thd_2 &&
					     delta_time_ms <= grip->large_detect_time_ms / 5)) {
						grip->large_finger_status[index] = TYPE_PALM_LONG_SIZE;
						judge_status = JUDGE_LARGE_OK;
					} else if (cur_p->rx_er >= lp->edge_finger_thd &&
						   delta_time_ms <= grip->large_detect_time_ms / 5) {
						grip->large_finger_status[index] = TYPE_EDGE_FINGER;
					} else if (grip->first_point[index].rx_er - cur_p->rx_er >=
						   lp->hold_finger_thd) {
						grip->large_finger_status[index] = TYPE_HOLD_FINGER;
					} else if (grip->first_point[index].rx_er <=
						   lp->normal_finger_thd_1 &&
						   cur_p->rx_er <= lp->normal_finger_thd_2 &&
						   cur_p->rx_press <= lp->normal_finger_thd_3) {
						grip->large_finger_status[index] = TYPE_NORMAL_FINGER;
						judge_status = JUDGE_LARGE_TIMEOUT;
					}
				} else if (cur_p->rx_press != 0 &&
					   !(grip->touch_dir == S6SY792_DIR_VERTICAL &&
					     grip->first_point[index].y <= grip->max_y / 2)) {
					/* long corner side */
					if (cur_p->rx_press >= lp->large_palm_thd_1 ||
					    (cur_p->rx_er >= lp->large_palm_thd_2 &&
					     delta_time_ms <= grip->large_detect_time_ms / 5)) {
						grip->large_finger_status[index] = TYPE_LARGE_PALM_CORNER;
						judge_status = JUDGE_LARGE_OK;
					} else if ((cur_p->rx_press + cur_p->tx_press >= lp->palm_thd_1) &&
						   (cur_p->tx_er >= lp->palm_thd_2 ||
						    cur_p->rx_er >= lp->palm_thd_2)) {
						grip->large_finger_status[index] = TYPE_PALM_CORNER;
						judge_status = JUDGE_LARGE_OK;
					} else if (cur_p->rx_press &&
						   cur_p->rx_er / cur_p->rx_press >= lp->small_palm_thd_1 &&
						   cur_p->rx_press <= lp->small_palm_thd_2) {
						grip->large_finger_status[index] = TYPE_SMALL_PALM_CORNER;
					} else if (cur_p->rx_er >= lp->edge_finger_thd &&
						   delta_time_ms <= grip->large_detect_time_ms / 5) {
						grip->large_finger_status[index] = TYPE_EDGE_FINGER;
					} else if (grip->first_point[index].rx_er - cur_p->rx_er >=
						   lp->hold_finger_thd) {
						grip->large_finger_status[index] = TYPE_HOLD_FINGER;
					}
				}
			}

			if ((side >> GRIP_SIDE_SHORT) & 0x01) {
				if (cur_p->rx_press == 0) { /* short side */
					if (cur_p->tx_press >= sp->large_palm_thd_1 ||
					    (cur_p->tx_er >= sp->large_palm_thd_2 &&
					     delta_time_ms <= grip->large_detect_time_ms / 5)) {
						grip->large_finger_status[index] = TYPE_PALM_SHORT_SIZE;
						judge_status = JUDGE_LARGE_OK;
					} else if (cur_p->tx_er >= sp->edge_finger_thd &&
						   delta_time_ms <= grip->large_detect_time_ms / 5) {
						grip->large_finger_status[index] = TYPE_EDGE_FINGER;
					} else if (grip->first_point[index].tx_er <=
						   sp->normal_finger_thd_1 &&
						   cur_p->tx_er <= sp->normal_finger_thd_2 &&
						   cur_p->tx_press <= sp->normal_finger_thd_3) {
						grip->large_finger_status[index] = TYPE_NORMAL_FINGER;
						judge_status = JUDGE_LARGE_TIMEOUT;
					}
				} else if (cur_p->tx_press != 0) { /* short corner side */
					if (cur_p->tx_press >= sp->large_palm_thd_1 ||
					    (cur_p->tx_er >= sp->large_palm_thd_2 &&
					     delta_time_ms <= grip->large_detect_time_ms / 5)) {
						grip->large_finger_status[index] = TYPE_LARGE_PALM_CORNER;
						judge_status = JUDGE_LARGE_OK;
					} else if ((cur_p->rx_press + cur_p->tx_press >= sp->palm_thd_1) &&
						   (cur_p->tx_er >= sp->palm_thd_2 ||
						    cur_p->rx_er >= sp->palm_thd_2)) {
						grip->large_finger_status[index] = TYPE_PALM_CORNER;
						judge_status = JUDGE_LARGE_OK;
					} else if (cur_p->tx_press &&
						   cur_p->tx_er / cur_p->tx_press >= sp->small_palm_thd_1 &&
						   cur_p->tx_press <= sp->small_palm_thd_2) {
						grip->large_finger_status[index] = TYPE_SMALL_PALM_CORNER;
					}
				}
			}
		} else {
			/* detection window elapsed: reject classified hold/edge fingers */
			if (grip->large_finger_status[index] == TYPE_EDGE_FINGER ||
			    grip->large_finger_status[index] == TYPE_HOLD_FINGER ||
			    grip->large_finger_status[index] == TYPE_SMALL_PALM_CORNER)
				judge_status = JUDGE_LARGE_OK;
			else
				judge_status = JUDGE_LARGE_TIMEOUT;
		}
	}

	return judge_status;
}

/* full reset once the delayed touch-up has been reported */
static void grip_status_reset(struct s6sy792_grip *grip, u8 index)
{
	grip->dead_out_status[index] = 0;
	grip->frame_cnt[index] = 0;
	grip->large_out_status[index] = 0;
	grip->large_reject[index] = 0;
	grip->makeup_cnt[index] = 0;
	grip->point_unmoved[index] = 0;
	grip->grip_hold_status[index] = 0;
	grip->large_finger_status[index] = 0;
	grip->large_point_status[index] = UP_POINT;
	grip->sync_up_makeup[index] = false;
}

/* per-slot reset on finger-up inside the handler: keeps the delayed-up
 * bookkeeping (grip_hold_status / sync_up_makeup) alive for the worker */
static void grip_handle_reset(struct s6sy792_grip *grip, u8 index)
{
	grip->dead_out_status[index] = 0;
	grip->frame_cnt[index] = 0;
	grip->large_out_status[index] = 0;
	grip->large_reject[index] = 0;
	grip->makeup_cnt[index] = 0;
	grip->point_unmoved[index] = 0;
	grip->large_finger_status[index] = 0;
	grip->large_point_status[index] = UP_POINT;
}

/* --- delayed touch-up reporting --- */

static void grip_report_up(struct s6sy792_grip *grip, u8 up_id)
{
	struct input_dev *input = grip->ts->input;
	u16 fiter_cnt, index_exp;
	int in;
	struct grip_point_info *latest;

	if (grip->sync_up_makeup[up_id]) {
		fiter_cnt = grip->coord_filter_cnt;
		latest = grip->latest_points[up_id];
		/* replay from the recorded position matching the last make-up point */
		index_exp = 0;
		for (in = 0; in < POINT_DIFF_CNT; in++) {
			if (latest[in].x == grip->coord_buf[(up_id + 1) * fiter_cnt - 1].x &&
			    latest[in].y == grip->coord_buf[(up_id + 1) * fiter_cnt - 1].y) {
				index_exp = in;
				break;
			}
		}

		for (in = index_exp; in < POINT_DIFF_CNT; in++) {
			if (!grip->grip_hold_status[up_id])
				return;

			input_mt_slot(input, up_id);
			input_mt_report_slot_state(input, MT_TOOL_FINGER, true);
			input_report_key(input, BTN_TOUCH, 1);
			input_report_key(input, BTN_TOOL_FINGER, 1);
			input_report_abs(input, ABS_MT_POSITION_X, latest[in].x);
			input_report_abs(input, ABS_MT_POSITION_Y, latest[in].y);
			input_sync(input);

			if (in < POINT_DIFF_CNT - 1 &&
			    latest[in + 1].x == latest[in].x &&
			    latest[in + 1].y == latest[in].y)
				continue;

			mutex_unlock(&grip->ts->lock);
			msleep(5);
			mutex_lock(&grip->ts->lock);
		}
	}

	if (!grip->grip_hold_status[up_id])
		return;

	input_mt_slot(input, up_id);
	input_mt_report_slot_state(input, MT_TOOL_FINGER, false);
	grip_status_reset(grip, up_id);

	if (grip->record_total_cnt)
		grip->record_total_cnt--;

	if (!grip->record_total_cnt) {
		input_report_key(input, BTN_TOUCH, 0);
		input_report_key(input, BTN_TOOL_FINGER, 0);
	}
	input_sync(input);
}

/* drain the delayed-up fifo; a single work item handles every pending id
 * so coalesced queue_work calls never lose an up event */
static void touch_report_work(struct work_struct *work)
{
	struct s6sy792_grip *grip = container_of(work, struct s6sy792_grip,
						 grip_up_work);
	u8 up_id;
	int ret;

	mutex_lock(&grip->ts->lock);
	while ((ret = kfifo_get(&grip->up_fifo, &up_id)) == 1) {
		if (up_id < S6SY792_MAX_CONTACTS)
			grip_report_up(grip, up_id);
	}
	mutex_unlock(&grip->ts->lock);
}

static enum hrtimer_restart touch_up_timer_func(struct hrtimer *hrtimer)
{
	struct s6sy792_grip *grip;
	int i;

	/* locate the grip struct; timer[0] offset only matches timer[0] */
	for (i = 0; i < S6SY792_MAX_CONTACTS; i++) {
		if (g_grip && &g_grip->grip_up_timer[i] == hrtimer)
			break;
	}
	if (i >= S6SY792_MAX_CONTACTS || !g_grip)
		return HRTIMER_NORESTART;

	grip = g_grip;
	queue_work(grip->grip_up_wq, &grip->grip_up_work);
	return HRTIMER_NORESTART;
}

/* queue a delayed up for a held finger */
static void grip_queue_delayed_up(struct s6sy792_grip *grip, int i)
{
	u8 up_id;

	if (hrtimer_active(&grip->grip_up_timer[i])) {
		hrtimer_cancel(&grip->grip_up_timer[i]);
		/* take back the pending up the still-active timer owns */
		if (!kfifo_get(&grip->up_fifo, &up_id))
			up_id = (u8)i;
	}

	kfifo_put(&grip->up_fifo, (u8)i);
	hrtimer_start(&grip->grip_up_timer[i],
		      ms_to_ktime(grip->condition_updelay_ms),
		      HRTIMER_MODE_REL);
}

/* --- main per-frame handler (ported from curved_large_handle) --- */

int s6sy792_grip_handle(struct s6sy792 *ts, int obj_attention,
			struct s6sy792_grip_point *points)
{
	struct s6sy792_grip *grip = g_grip;
	int i, j;
	bool is_exit, dead_out;
	int obj_final = obj_attention;
	u16 large_side = 0, fiter_cnt;
	enum large_judge_status judge_state;
	u16 fx, fy;

	if (!grip || grip->ts != ts || !grip->enabled ||
	    (grip->grip_disable_level & (1 << GRIP_DISABLE_LARGE)))
		return obj_attention;

	fiter_cnt = grip->coord_filter_cnt;

	for (i = 0; i < S6SY792_MAX_CONTACTS; i++) {
		if (((obj_attention & GRIP_BIT_MASK) >> i) & 0x01) { /* finger down */
			grip->frame_cnt[i]++;
			grip->cur_tx_press[i] = points[i].tx_press;
			grip->cur_rx_press[i] = points[i].rx_press;
			grip->cur_tx_er[i] = points[i].tx_er;
			grip->cur_rx_er[i] = points[i].rx_er;

			if (grip->large_out_status[i]) { /* already outside the judge zone */
				grip_record_latest(grip, i, points[i].x, points[i].y);

				if (grip->makeup_cnt[i] > 0) {
					if (grip->makeup_cnt[i] <= fiter_cnt) {
						grip_makeup_point(grip, i, &points[i]);
					} else {
						grip->makeup_cnt[i] = MAKEUP_REAL_POINT;
					}
				}
				continue;
			}

			if (!(((grip->obj_prev_bit & GRIP_BIT_MASK) >> i) & 0x01)) {
				/* first frame: init filter buffers and record first point */
				grip_init_filter(grip, i, points[i].x, points[i].y);
				grip->first_point[i].x = points[i].x;
				grip->first_point[i].y = points[i].y;
				grip->first_point[i].tx_press = points[i].tx_press;
				grip->first_point[i].rx_press = points[i].rx_press;
				grip->first_point[i].tx_er = points[i].tx_er;
				grip->first_point[i].rx_er = points[i].rx_er;
				grip->first_point[i].time_ms = ktime_to_ms(ktime_get());

				if (grip->large_point_status[i] == UP_POINT) {
					grip->large_point_status[i] = DOWN_POINT_NEED_MAKEUP;

					for (j = 0; j < S6SY792_MAX_CONTACTS; j++) {
						if ((((obj_attention & GRIP_BIT_MASK) >> j) & 0x01) &&
						    i != j) {
							if (!(((grip->obj_prev_bit & GRIP_BIT_MASK) >> j) & 0x01))
								grip->large_point_status[i] = DOWN_POINT;
							grip->large_point_status[j] = DOWN_POINT;
						}
					}
				}

				is_exit = large_area_judged_curved(grip, &large_side, points, i);
				if (is_exit)
					grip->lastest_down_time_ms = ktime_to_ms(ktime_get());
			}

			grip->point_unmoved[i] =
				(points[i].x == grip->coord_buf[i * fiter_cnt].x &&
				 points[i].y == grip->coord_buf[i * fiter_cnt].y);

			grip_record_latest(grip, i, points[i].x, points[i].y);
			is_exit = large_area_judged_curved(grip, &large_side, points, i);

			if (is_exit) {
				grip->large_out_status[i] = true;

				if (!grip->point_unmoved[i])
					grip_makeup_point(grip, i, &points[i]);
			} else if (TYPE_REJECT_DONE == grip->large_reject[i]) {
				obj_final &= ~(1 << i); /* keep masking the rejected finger */
			} else {
				/* a held finger stays put; a swipe covers ground.  Once
				 * the finger has moved clearly out of its landing
				 * spot inside the judge window, release it instead of
				 * holding — otherwise edge-started swipes (back
				 * gesture) are swallowed until the 150ms timeout and
				 * arrive as a compressed tap the framework drops.
				 * 4.19 achieves this via the condition zones.
				 */
				if (TYPE_REJECT_HOLD == grip->large_reject[i] &&
				    (abs(grip->first_point[i].x - points[i].x) >
				     grip->curved_large_width[2] ||
				     abs(grip->first_point[i].y - points[i].y) >
				     grip->curved_large_width[2])) {
					grip->large_out_status[i] = true;
					grip->point_unmoved[i] = false;
					grip_makeup_point(grip, i, &points[i]);
					continue;
				}

				judge_state = large_shape_judged_curved(grip, large_side, points, i);

				if (JUDGE_LARGE_OK == judge_state) {
					obj_final &= ~(1 << i);
					grip->large_reject[i] = TYPE_REJECT_DONE;
				} else if (JUDGE_LARGE_TIMEOUT == judge_state) {
					grip->large_out_status[i] = true;

					if (!grip->point_unmoved[i])
						grip_makeup_point(grip, i, &points[i]);
				} else {
					obj_final &= ~(1 << i); /* keep judging next frames */
					grip->large_reject[i] = TYPE_REJECT_HOLD;
				}
			}
		} else { /* finger up */
			if (!grip->large_out_status[i] &&
			    TYPE_REJECT_DONE == grip->large_reject[i]) {
				/* rejected: swallow the up */
			} else if (grip->large_point_status[i] != DOWN_POINT_NEED_MAKEUP &&
				   !grip->large_out_status[i] &&
				   TYPE_REJECT_HOLD == grip->large_reject[i]) {
				/* short click fully inside the zone: swallow */
			} else if ((grip->first_point[i].time_ms - grip->lastest_down_time_ms <=
				    grip->down_delta_time_ms) &&
				   !grip->large_out_status[i] &&
				   TYPE_REJECT_HOLD == grip->large_reject[i]) {
				/* quick tap right after another land: swallow */
			} else if (!grip->large_out_status[i] &&
				   TYPE_REJECT_HOLD == grip->large_reject[i]) {
				/* genuine edge grip: replay from the recorded first position
				 * and delay the up so the framework sees a normal touch */
				fx = grip->coord_buf[i * fiter_cnt].x;
				fy = grip->coord_buf[i * fiter_cnt].y;

				dead_out = dead_grip_judged(grip, fx, fy);

				if (dead_out || !grip->point_unmoved[i]) {
					points[i].x = fx;
					points[i].y = fy;
					points[i].status = 1;
					grip->grip_hold_status[i] = 1;
					obj_final |= (1 << i);
					grip->sync_up_makeup[i] = true;
					grip_queue_delayed_up(grip, i);
				} else {
					/* landed in the dead zone: swallow */
				}
			} else if (grip->makeup_cnt[i] &&
				   MAKEUP_REAL_POINT != grip->makeup_cnt[i]) {
				/* was making up when the finger lifted: report the last
				 * real point now and let the delayed-up worker replay
				 * the remaining trajectory before the final up */
				points[i].x = grip->coord_buf[(i + 1) * fiter_cnt - 1].x;
				points[i].y = grip->coord_buf[(i + 1) * fiter_cnt - 1].y;
				points[i].status = 1;
				grip->grip_hold_status[i] = 1;
				obj_final |= (1 << i);
				grip->sync_up_makeup[i] = true;
				grip_queue_delayed_up(grip, i);
			}

			grip_handle_reset(grip, i);
		}
	}

	grip->obj_prev_bit = obj_attention;
	grip->record_total_cnt = hweight32(obj_final & GRIP_BIT_MASK);
	return obj_final;
}

/* --- proc interface for the ColorOS framework --- */

static int grip_proc_show(struct seq_file *m, void *v)
{
	struct s6sy792_grip *grip = m->private;
	int i;

	seq_printf(m, "grip_disable_level:%d\n", grip->grip_disable_level);
	seq_printf(m, "touch_dir:%d\n", grip->touch_dir);
	seq_printf(m, "large_detect_time_ms:%d\n", grip->large_detect_time_ms);
	seq_printf(m, "record_total_cnt:%d\n", grip->record_total_cnt);
	seq_printf(m, "obj_prev_bit:0x%x\n", grip->obj_prev_bit);
	for (i = 0; i < S6SY792_MAX_CONTACTS; i++) {
		if (!((grip->obj_prev_bit >> i) & 0x01))
			continue;
		seq_printf(m,
			   "id%d: x=%u y=%u tx_press=%u rx_press=%u tx_er=%u rx_er=%u frames=%u reject=%u finger_status=%u out=%u\n",
			   i, grip->latest_points[i][0].x, grip->latest_points[i][0].y,
			   grip->cur_tx_press[i], grip->cur_rx_press[i],
			   grip->cur_tx_er[i], grip->cur_rx_er[i],
			   grip->frame_cnt[i], grip->large_reject[i],
			   grip->large_finger_status[i], grip->large_out_status[i]);
	}
	return 0;
}

static int grip_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, grip_proc_show, pde_data(inode));
}

static ssize_t grip_proc_write(struct file *file, const char __user *buffer,
			       size_t count, loff_t *ppos)
{
	struct s6sy792_grip *grip = pde_data(file_inode(file));
	char kbuf[64];
	int val;

	if (!grip || count >= sizeof(kbuf))
		return count;
	if (copy_from_user(kbuf, buffer, count))
		return count;
	kbuf[count] = '\0';

	/* framework command: "mod para grip_disable_level:N" sets category
	 * bit N (disable that category), matching the stock parser; a mask
	 * value is also accepted for direct control */
	if (sscanf(kbuf, "mod para grip_disable_level:%d", &val) == 1 ||
	    sscanf(kbuf, "grip_disable_level:%d", &val) == 1) {
		mutex_lock(&grip->grip_mutex);
		if (val < 0)
			grip->grip_disable_level = 0;
		else if (val <= 2)
			grip->grip_disable_level |= 1 << val;
		else
			grip->grip_disable_level = (u8)val & 0x7;
		mutex_unlock(&grip->grip_mutex);
	}

	return count;
}

static const struct proc_ops grip_proc_fops = {
	.proc_open = grip_proc_open,
	.proc_read = seq_read,
	.proc_write = grip_proc_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

/* --- DT parsing and zone construction --- */

static void grip_zone_add(struct s6sy792_grip *grip, struct list_head *head,
			  const char *name, u16 start_x, u16 start_y,
			  u16 x_width, u16 y_width, u16 exit_thd,
			  u16 exit_tx_er, u16 exit_rx_er,
			  u16 support_dir, u16 grip_side)
{
	struct grip_zone_area *zone;

	zone = kzalloc(sizeof(*zone), GFP_KERNEL);
	if (!zone)
		return;

	zone->start_x = start_x;
	zone->start_y = start_y;
	zone->x_width = x_width;
	zone->y_width = y_width;
	zone->exit_thd = exit_thd;
	zone->exit_tx_er = exit_tx_er;
	zone->exit_rx_er = exit_rx_er;
	zone->support_dir = support_dir;
	zone->grip_side = grip_side;
	strscpy(zone->name, name, GRIP_TAG_SIZE);
	list_add_tail(&zone->area_list, head);
}

#define GRIP_DIR_ALL ((1 << S6SY792_DIR_VERTICAL) | \
		      (1 << S6SY792_DIR_LANDSCAPE_90) | \
		      (1 << S6SY792_DIR_LANDSCAPE_270))
#define GRIP_DIR_LANDSCAPE ((1 << S6SY792_DIR_LANDSCAPE_90) | \
			    (1 << S6SY792_DIR_LANDSCAPE_270))

static void grip_parse_judge_para(struct device_node *np,
				  struct curved_judge_para *para,
				  const char *prop, const u32 def[11])
{
	u32 v[11];
	int ret = of_property_read_u32_array(np, prop, v, 11);

	if (ret)
		memcpy(v, def, sizeof(v));

	/* DT array order (matches 4.19 kernel_grip_init):
	 * large_palm_thd_1, large_palm_thd_2, edge_finger_thd, hold_finger_thd,
	 * normal_finger_thd_1..3, palm_thd_1, palm_thd_2,
	 * small_palm_thd_1, small_palm_thd_2
	 */
	para->large_palm_thd_1 = v[0];
	para->large_palm_thd_2 = v[1];
	para->edge_finger_thd = v[2];
	para->hold_finger_thd = v[3];
	para->normal_finger_thd_1 = v[4];
	para->normal_finger_thd_2 = v[5];
	para->normal_finger_thd_3 = v[6];
	para->palm_thd_1 = v[7];
	para->palm_thd_2 = v[8];
	para->small_palm_thd_1 = v[9];
	para->small_palm_thd_2 = v[10];
}

static int grip_parse_dt(struct s6sy792_grip *grip, struct device *dev)
{
	struct device_node *np = dev->of_node;
	u32 tmp;
	u32 makeup[5];
	static const u32 long_def[11] = { 7, 90, 55, 30, 30, 20, 4, 7, 5, 3, 3 };
	static const u32 short_def[11] = { 7, 90, 55, 0, 30, 20, 4, 7, 5, 2, 2 };
	int ret, i, j;
	grip->max_x = grip->ts->max_x;
	grip->max_y = grip->ts->max_y;

	ret = of_property_read_u32(np, "prevention,grip_disable_level", &tmp);
	grip->grip_disable_level = ret ? 0 : (u8)(tmp & 0x7);

	grip->condition_frame_limit = 40;
	grip->condition_updelay_ms = 50;

	grip->large_detect_time_ms = 150;
	if (!of_property_read_u32(np, "prevention,grip_large_detect_time", &tmp))
		grip->large_detect_time_ms = (u16)tmp;

	grip->down_delta_time_ms = 100;
	if (!of_property_read_u32(np, "prevention,grip_down_delta_time", &tmp))
		grip->down_delta_time_ms = tmp;

	/* curved large zone geometry: ver, hor, exit_thd, exit_tx_er, exit_rx_er */
	{
		u32 cw[5];

		if (of_property_read_u32_array(np, "prevention,curved_large_area_width",
					       cw, 5)) {
			cw[0] = 100;
			cw[1] = 100;
			cw[2] = 80;
			cw[3] = 2;
			cw[4] = 2;
		}
		for (i = 0; i < 5; i++)
			grip->curved_large_width[i] = (u16)cw[i];
	}

	grip_parse_judge_para(np, &grip->long_side_para,
			      "prevention,large_curved_long_judge_para", long_def);
	grip_parse_judge_para(np, &grip->short_side_para,
			      "prevention,large_curved_short_judge_para", short_def);

	/* make-up filter: cnt + weights */
	if (of_property_read_u32_array(np, "prevention,makeup_cnt_weight", makeup, 5)) {
		makeup[0] = 4;
		makeup[1] = 1;
		makeup[2] = 2;
		makeup[3] = 2;
		makeup[4] = 1;
	}
	grip->coord_filter_cnt = clamp_t(u32, makeup[0], 1, 16);

	grip->coord_buf = kzalloc(S6SY792_MAX_CONTACTS * grip->coord_filter_cnt *
				  sizeof(struct coord_buffer), GFP_KERNEL);
	if (!grip->coord_buf)
		return -ENOMEM;

	for (i = 0; i < S6SY792_MAX_CONTACTS; i++) {
		for (j = 0; j < grip->coord_filter_cnt; j++)
			grip->coord_buf[i * grip->coord_filter_cnt + j].weight =
				(u16)makeup[j + 1];
	}

	return 0;
}

static void grip_zones_init(struct s6sy792_grip *grip)
{
	u16 mx = grip->max_x, my = grip->max_y;
	u16 ver_w = grip->curved_large_width[0];
	u16 hor_w = grip->curved_large_width[1];
	u16 exit_thd = grip->curved_large_width[2];
	u16 exit_tx_er = grip->curved_large_width[3];
	u16 exit_rx_er = grip->curved_large_width[4];

	/* curved large zones, one per side per orientation */
	grip_zone_add(grip, &grip->large_zone_list, "curved_ver_left_large",
		      0, 0, ver_w, my, exit_thd, exit_tx_er, exit_rx_er,
		      GRIP_DIR_ALL, 1 << GRIP_SIDE_LONG);
	grip_zone_add(grip, &grip->large_zone_list, "curved_ver_right_large",
		      mx - ver_w, 0, ver_w, my, exit_thd, exit_tx_er, exit_rx_er,
		      GRIP_DIR_ALL, 1 << GRIP_SIDE_LONG);
	grip_zone_add(grip, &grip->large_zone_list, "curved_hor_left_large",
		      0, 0, mx, hor_w, exit_thd, exit_tx_er, exit_rx_er,
		      GRIP_DIR_LANDSCAPE, 1 << GRIP_SIDE_SHORT);
	grip_zone_add(grip, &grip->large_zone_list, "curved_hor_right_large",
		      0, my - hor_w, mx, hor_w, exit_thd, exit_tx_er, exit_rx_er,
		      GRIP_DIR_LANDSCAPE, 1 << GRIP_SIDE_SHORT);

	/* dead zones: rivena ships zero width (disabled) but keeps the knob */
	grip_zone_add(grip, &grip->dead_zone_list, "ver_left_dead",
		      0, 0, 0, my, 0, 0, 0, GRIP_DIR_ALL, 1 << GRIP_SIDE_LONG);
	grip_zone_add(grip, &grip->dead_zone_list, "ver_right_dead",
		      mx, 0, 0, my, 0, 0, 0, GRIP_DIR_ALL, 1 << GRIP_SIDE_LONG);
}

int s6sy792_grip_init(struct s6sy792 *ts, struct proc_dir_entry *tp_dir)
{
	struct s6sy792_grip *grip;
	struct proc_dir_entry *ent;
	int ret, i;

	if (!of_property_read_bool(ts->client->dev.of_node, "prevention,curved_screen"))
		return 0; /* feature not enabled for this panel */

	grip = kzalloc(sizeof(*grip), GFP_KERNEL);
	if (!grip)
		return -ENOMEM;

	grip->ts = ts;
	mutex_init(&grip->grip_mutex);
	INIT_LIST_HEAD(&grip->dead_zone_list);
	INIT_LIST_HEAD(&grip->large_zone_list);

	ret = grip_parse_dt(grip, &ts->client->dev);
	if (ret) {
		kfree(grip);
		return ret;
	}

	ret = kfifo_alloc(&grip->up_fifo, PAGE_SIZE, GFP_KERNEL);
	if (ret) {
		kfree(grip->coord_buf);
		kfree(grip);
		return ret;
	}

	for (i = 0; i < S6SY792_MAX_CONTACTS; i++)
		hrtimer_setup(&grip->grip_up_timer[i], touch_up_timer_func,
			      CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	INIT_WORK(&grip->grip_up_work, touch_report_work);

	grip->grip_up_wq = create_singlethread_workqueue("s6sy792_grip_up");
	if (!grip->grip_up_wq) {
		kfifo_free(&grip->up_fifo);
		kfree(grip->coord_buf);
		kfree(grip);
		return -ENOMEM;
	}

	grip_zones_init(grip);
	grip->enabled = true;
	g_grip = grip;

	/* proc node the ColorOS framework writes ("kernel_grip_handle") */
	if (tp_dir) {
		ent = proc_create_data("kernel_grip_handle", 0666, tp_dir,
				       &grip_proc_fops, grip);
		if (!ent)
			dev_warn(&ts->client->dev,
				 "kernel_grip_handle proc create failed\n");
	}

	dev_info(&ts->client->dev,
		 "curved grip rejection enabled: ver=%u hor=%u detect=%ums filter=%u\n",
		 grip->curved_large_width[0], grip->curved_large_width[1],
		 grip->large_detect_time_ms, grip->coord_filter_cnt);

	return 0;
}

void s6sy792_grip_destroy(struct s6sy792 *ts)
{
	struct s6sy792_grip *grip = g_grip;
	struct grip_zone_area *zone, *tmp;
	int i;

	if (!grip || grip->ts != ts)
		return;

	g_grip = NULL;
	grip->enabled = false;
	for (i = 0; i < S6SY792_MAX_CONTACTS; i++)
		hrtimer_cancel(&grip->grip_up_timer[i]);
	destroy_workqueue(grip->grip_up_wq);
	kfifo_free(&grip->up_fifo);

	list_for_each_entry_safe(zone, tmp, &grip->dead_zone_list, area_list) {
		list_del(&zone->area_list);
		kfree(zone);
	}
	list_for_each_entry_safe(zone, tmp, &grip->large_zone_list, area_list) {
		list_del(&zone->area_list);
		kfree(zone);
	}

	kfree(grip->coord_buf);
	kfree(grip);
}

void s6sy792_grip_set_direction(struct s6sy792 *ts, u8 dir)
{
	struct s6sy792_grip *grip = g_grip;

	if (!grip || grip->ts != ts || dir > 2)
		return;

	mutex_lock(&grip->grip_mutex);
	grip->touch_dir = dir;
	mutex_unlock(&grip->grip_mutex);
}
