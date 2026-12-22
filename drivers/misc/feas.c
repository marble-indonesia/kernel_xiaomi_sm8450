// SPDX-License-Identifier: GPL-2.0-only
/*
 * Frame Energy-Aware Scheduler (FEAS) Microsecond Reflex Driver
 *
 * Clean-room hybrid reflex plane for Android games:
 *  - Receives zero-backpressure frame queue events via /dev/feas ioctl
 *    directly from BLASTBufferQueue::onFrameAvailable.
 *  - Elects the primary fullscreen EGL/Vulkan producer per foreground game UID.
 *  - Tracks dual bottleneck metrics:
 *      1) Performance-cluster bottleneck CPU active duty cycle (get_cpu_idle_time)
 *      2) Pure GPU execution ratio via sync_file dma_fence completion callbacks
 *  - Auto-locks onto canonical game FPS targets (120/90/60/45/40/30) while
 *    preventing starvation-induced downward mislocks.
 *  - Drives per-policy freq_qos ceilings along an asymmetric Prime-cliff-first
 *    energy curve, with sub-frame hrtimer overtime rescue on a SCHED_FIFO
 *    kthread_worker and automatic idle watchdog release.
 */

#define pr_fmt(fmt) "feas: " fmt

#include <linux/atomic.h>
#include <linux/compat.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/cred.h>
#include <linux/dma-fence.h>
#include <linux/fs.h>
#include <linux/hrtimer.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm_qos.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/spinlock.h>
#include <linux/sync_file.h>
#include <linux/sysfs.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <uapi/linux/feas.h>

#define FEAS_MAX_CLUSTERS		4
#define FEAS_MAX_CPUS			16
#define FEAS_MAX_LEVELS			32
#define FEAS_PRODUCER_SLOTS		4
#define FEAS_FENCE_SLOTS		8
#define FEAS_WINDOW_FRAMES		5
#define FEAS_UTIL_WINDOW		3

/* Producer filtering & election thresholds */
#define FEAS_MIN_DIM_PX			320U
#define FEAS_MIN_AREA_PX		250000ULL
#define FEAS_PRIMARY_SILENCE_NS		(150ULL * NSEC_PER_MSEC)
#define FEAS_IDLE_RELEASE_MS		80U
#define FEAS_MAX_VALID_FRAME_NS		(120ULL * NSEC_PER_MSEC)
#define FEAS_MIN_VALID_FRAME_NS		(3ULL * NSEC_PER_MSEC)

/* Sub-frame rescue & feed-forward touch boost */
#define FEAS_RESCUE_HOLD_NS		(3ULL * NSEC_PER_MSEC)
#define FEAS_DEFAULT_TOUCH_BOOST_MS	120U
#define FEAS_TOUCH_CEILING_LEVEL	2

/* Android NATIVE_WINDOW_API_* constants */
#define NW_API_EGL			1
#define NW_API_CPU			2

static const u32 feas_fps_buckets[] = { 120, 90, 60, 45, 40, 30 };

struct feas_cluster {
	struct cpufreq_policy *policy;
	struct freq_qos_request max_req;
	struct freq_qos_request min_req;
	cpumask_t cpus;
	int first_cpu;
	u32 *freqs;
	int nr_freqs;
	s32 rescue_min_khz;
	s32 applied_max_khz;
	s32 applied_min_khz;
	bool qos_active;
};

struct feas_level {
	s32 max_khz[FEAS_MAX_CLUSTERS];
};

struct feas_producer {
	u64 id;
	u64 last_ns;
	u64 last_frame_num;
	u64 area;
	s32 api;
	u32 consecutive_frames;
};

enum feas_fence_state {
	FEAS_SLOT_FREE = 0,
	FEAS_SLOT_PENDING,
	FEAS_SLOT_DONE,
};

struct feas_fence_slot {
	struct dma_fence_cb cb;
	struct dma_fence *fence;
	u64 queue_ns;
	enum feas_fence_state state;
};

struct feas_cpu_snap {
	u64 idle_us;
	u64 wall_us;
	bool valid;
};

struct feas_state {
	/* Control plane parameters */
	bool enabled;
	u32 active_uid;
	u32 budget_permille;	/* Default 680 (68%) */
	u32 max_fps;		/* Display Hz ceiling, default 120 */
	u32 target_fps_override;/* 0 = auto-lock */

	/* Cluster & OPP table (protected by qos_mutex during init/apply) */
	struct mutex qos_mutex;
	struct feas_cluster clusters[FEAS_MAX_CLUSTERS];
	int nr_clusters;
	struct feas_level levels[FEAS_MAX_LEVELS];
	int nr_levels;
	cpumask_t perf_cpus;
	bool clusters_ready;

	/* Fast reflex plane (protected by lock) */
	spinlock_t lock;
	struct feas_producer producers[FEAS_PRODUCER_SLOTS];
	u64 primary_producer_id;

	/* Frame timing & auto-FPS lock */
	bool has_prev_frame;
	u64 last_frame_ns;
	u32 locked_fps;
	u64 target_frame_ns;
	u32 fast_fps_streak;
	u32 slow_bucket_fps;
	u32 slow_fps_streak;

	u64 frame_dt_ring[FEAS_WINDOW_FRAMES];
	u32 frame_dt_count;
	u32 frame_dt_idx;

	/* Bottleneck CPU utilization tracking */
	struct feas_cpu_snap cpu_snaps[FEAS_MAX_CPUS];
	u32 u_cpu_ring[FEAS_UTIL_WINDOW];
	u32 u_cpu_count;
	u32 u_cpu_idx;
	u32 last_u_cpu;

	/* GPU fence completion tracking */
	struct feas_fence_slot fence_slots[FEAS_FENCE_SLOTS];
	struct dma_fence *latest_fence;
	u64 last_gpu_done_ns;
	u64 last_gpu_exec_ns;
	u32 last_u_gpu;

	/* Control law level & boost timers */
	int cur_level;
	int desired_level;
	u32 stable_down_streak;
	bool qos_released;
	u64 rescue_boost_until_ns;
	u64 touch_boost_until_ns;

	struct hrtimer rescue_timer;
	struct hrtimer rescue_clear_timer;
	struct hrtimer idle_timer;

	/* RT QoS worker */
	struct kthread_worker *worker;
	struct kthread_work qos_work;

	/* Sysfs kobject */
	struct kobject *kobj;

	/* Telemetry counters */
	u64 stat_frames;
	u64 stat_step_ups;
	u64 stat_step_downs;
	u64 stat_gpu_skips;
	u64 stat_rescues;
	u64 stat_idle_releases;
};

static struct feas_state feas_ctx;

static int cmp_u32_asc(const void *a, const void *b)
{
	u32 va = *(const u32 *)a;
	u32 vb = *(const u32 *)b;

	if (va < vb)
		return -1;
	if (va > vb)
		return 1;
	return 0;
}

static inline u64 fps_to_period_ns(u32 fps)
{
	return fps ? div64_u64(NSEC_PER_SEC, fps) : 8333333ULL;
}

static u32 clamp_fps_to_ceiling(u32 fps, u32 max_fps)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(feas_fps_buckets); i++) {
		if (feas_fps_buckets[i] <= max_fps &&
		    feas_fps_buckets[i] <= fps)
			return feas_fps_buckets[i];
	}
	return 30;
}

static u32 match_fps_bucket(u64 dt_ns, u32 max_fps)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(feas_fps_buckets); i++) {
		u32 b = feas_fps_buckets[i];
		u64 period;
		u64 diff;

		if (b > max_fps)
			continue;
		period = fps_to_period_ns(b);
		diff = (dt_ns > period) ? (dt_ns - period) : (period - dt_ns);
		/* Match within +/- 11% of canonical period */
		if (diff * 100ULL <= period * 11ULL)
			return b;
	}
	return 0;
}

/* Must be called in process context outside feas_ctx.lock */
static void feas_reap_done_fences(void)
{
	struct dma_fence *to_put[FEAS_FENCE_SLOTS];
	int n_put = 0;
	unsigned long flags;
	int i;

	spin_lock_irqsave(&feas_ctx.lock, flags);
	for (i = 0; i < FEAS_FENCE_SLOTS; i++) {
		struct feas_fence_slot *slot = &feas_ctx.fence_slots[i];

		if (slot->state == FEAS_SLOT_DONE) {
			to_put[n_put++] = slot->fence;
			slot->fence = NULL;
			slot->state = FEAS_SLOT_FREE;
		}
	}
	spin_unlock_irqrestore(&feas_ctx.lock, flags);

	for (i = 0; i < n_put; i++) {
		if (to_put[i])
			dma_fence_put(to_put[i]);
	}
}

static void feas_reset_session_locked(u64 now_ns)
{
	u32 init_fps;

	memset(feas_ctx.producers, 0, sizeof(feas_ctx.producers));
	feas_ctx.primary_producer_id = 0;
	feas_ctx.has_prev_frame = false;
	feas_ctx.last_frame_ns = now_ns;

	init_fps = feas_ctx.target_fps_override ?
		   clamp_fps_to_ceiling(feas_ctx.target_fps_override, feas_ctx.max_fps) :
		   clamp_fps_to_ceiling(feas_ctx.max_fps, feas_ctx.max_fps);
	feas_ctx.locked_fps = init_fps;
	feas_ctx.target_frame_ns = fps_to_period_ns(init_fps);
	feas_ctx.fast_fps_streak = 0;
	feas_ctx.slow_bucket_fps = 0;
	feas_ctx.slow_fps_streak = 0;

	feas_ctx.frame_dt_count = 0;
	feas_ctx.frame_dt_idx = 0;
	feas_ctx.u_cpu_count = 0;
	feas_ctx.u_cpu_idx = 0;
	feas_ctx.last_u_cpu = 0;
	feas_ctx.last_u_gpu = 0;
	feas_ctx.last_gpu_exec_ns = 0;
	memset(feas_ctx.cpu_snaps, 0, sizeof(feas_ctx.cpu_snaps));

	feas_ctx.cur_level = 0;
	feas_ctx.desired_level = 0;
	feas_ctx.stable_down_streak = 0;
	feas_ctx.qos_released = true;
	feas_ctx.rescue_boost_until_ns = 0;
	feas_ctx.touch_boost_until_ns = 0;
}

static void feas_build_levels_locked(void)
{
	int n = feas_ctx.nr_clusters;
	int lvl = 0;
	int c;

	memset(feas_ctx.levels, 0, sizeof(feas_ctx.levels));

	/* Level 0 is always completely uncapped across all clusters */
	for (c = 0; c < n; c++)
		feas_ctx.levels[0].max_khz[c] = FREQ_QOS_MAX_DEFAULT_VALUE;
	lvl = 1;

	if (n >= 3) {
		struct feas_cluster *lit = &feas_ctx.clusters[0];
		struct feas_cluster *big = &feas_ctx.clusters[1];
		struct feas_cluster *prm = &feas_ctx.clusters[2];
		u32 big_top = big->freqs[big->nr_freqs - 1];
		int prm_anchor = prm->nr_freqs - 1;
		int cliff_count = 0;
		int p_idx, b_idx;

		/*
		 * Phase 1: Shave Prime cluster's top voltage/power cliff first
		 * (up to 3 top OPPs down toward Big's max frequency) while
		 * keeping Big and Little completely uncapped.
		 */
		for (p_idx = prm->nr_freqs - 2;
		     p_idx >= 0 && cliff_count < 3 && lvl < FEAS_MAX_LEVELS;
		     p_idx--) {
			if (prm->freqs[p_idx] < big_top - 150000U)
				break;
			feas_ctx.levels[lvl].max_khz[0] = FREQ_QOS_MAX_DEFAULT_VALUE;
			feas_ctx.levels[lvl].max_khz[1] = FREQ_QOS_MAX_DEFAULT_VALUE;
			feas_ctx.levels[lvl].max_khz[2] = (s32)prm->freqs[p_idx];
			for (c = 3; c < n; c++)
				feas_ctx.levels[lvl].max_khz[c] = FREQ_QOS_MAX_DEFAULT_VALUE;
			prm_anchor = p_idx;
			cliff_count++;
			lvl++;
		}

		/*
		 * Phase 2: Step Big and Prime down synchronously while keeping
		 * Prime >= Big, and keep Little uncapped until the bottom half
		 * of the energy table (never capping Little below ~1.19 GHz).
		 */
		for (b_idx = big->nr_freqs - 1;
		     b_idx >= 0 && lvl < FEAS_MAX_LEVELS;
		     b_idx--) {
			s32 lit_cap = FREQ_QOS_MAX_DEFAULT_VALUE;
			s32 big_cap = (s32)big->freqs[b_idx];
			s32 prm_cap;
			int mapped_p = 0;

			if (big->nr_freqs > 1)
				mapped_p = (b_idx * prm_anchor) / (big->nr_freqs - 1);
			while (mapped_p < prm->nr_freqs - 1 &&
			       prm->freqs[mapped_p] < (u32)big_cap)
				mapped_p++;
			prm_cap = (s32)prm->freqs[mapped_p];

			if (b_idx < big->nr_freqs / 2 && lit->nr_freqs > 1) {
				int floor_idx = lit->nr_freqs / 2;
				int span = (lit->nr_freqs - 1) - floor_idx;
				int l_idx = floor_idx +
					    (b_idx * span) / max(1, big->nr_freqs / 2);

				while (l_idx < lit->nr_freqs - 1 &&
				       lit->freqs[l_idx] < 1190400U)
					l_idx++;
				lit_cap = (s32)lit->freqs[l_idx];
			}

			/* Skip duplicate adjacent tuple */
			if (feas_ctx.levels[lvl - 1].max_khz[0] == lit_cap &&
			    feas_ctx.levels[lvl - 1].max_khz[1] == big_cap &&
			    feas_ctx.levels[lvl - 1].max_khz[2] == prm_cap)
				continue;

			feas_ctx.levels[lvl].max_khz[0] = lit_cap;
			feas_ctx.levels[lvl].max_khz[1] = big_cap;
			feas_ctx.levels[lvl].max_khz[2] = prm_cap;
			for (c = 3; c < n; c++)
				feas_ctx.levels[lvl].max_khz[c] = prm_cap;
			lvl++;
		}
	} else if (n == 2) {
		struct feas_cluster *lit = &feas_ctx.clusters[0];
		struct feas_cluster *big = &feas_ctx.clusters[1];
		int b_idx;

		for (b_idx = big->nr_freqs - 1;
		     b_idx >= 0 && lvl < FEAS_MAX_LEVELS;
		     b_idx--) {
			s32 lit_cap = FREQ_QOS_MAX_DEFAULT_VALUE;
			s32 big_cap = (s32)big->freqs[b_idx];

			if (b_idx < big->nr_freqs / 2 && lit->nr_freqs > 1) {
				int l_idx = (lit->nr_freqs / 2) +
					    (b_idx * (lit->nr_freqs / 2)) /
					    max(1, big->nr_freqs / 2);
				lit_cap = (s32)lit->freqs[min(l_idx, lit->nr_freqs - 1)];
			}
			feas_ctx.levels[lvl].max_khz[0] = lit_cap;
			feas_ctx.levels[lvl].max_khz[1] = big_cap;
			lvl++;
		}
	} else if (n == 1) {
		struct feas_cluster *cl = &feas_ctx.clusters[0];
		int idx;

		for (idx = cl->nr_freqs - 1;
		     idx >= 0 && lvl < FEAS_MAX_LEVELS;
		     idx--) {
			feas_ctx.levels[lvl].max_khz[0] = (s32)cl->freqs[idx];
			lvl++;
		}
	}

	feas_ctx.nr_levels = lvl;
}

static int feas_init_clusters_locked(void)
{
	cpumask_t visited;
	int cpu, i;

	if (feas_ctx.clusters_ready)
		return 0;

	cpumask_clear(&visited);
	cpumask_clear(&feas_ctx.perf_cpus);
	feas_ctx.nr_clusters = 0;

	for_each_possible_cpu(cpu) {
		struct cpufreq_policy *policy;
		struct cpufreq_frequency_table *pos;
		struct feas_cluster *cl;
		u32 *freqs;
		int count = 0, unique = 0, ret;

		if (cpumask_test_cpu(cpu, &visited))
			continue;
		if (feas_ctx.nr_clusters >= FEAS_MAX_CLUSTERS)
			break;

		policy = cpufreq_cpu_get(cpu);
		if (!policy)
			continue;

		cpumask_or(&visited, &visited, policy->related_cpus);

		if (!policy->freq_table) {
			cpufreq_cpu_put(policy);
			continue;
		}

		cpufreq_for_each_valid_entry(pos, policy->freq_table)
			count++;
		if (count <= 0) {
			cpufreq_cpu_put(policy);
			continue;
		}

		freqs = kcalloc(count, sizeof(u32), GFP_KERNEL);
		if (!freqs) {
			cpufreq_cpu_put(policy);
			goto err_cleanup;
		}

		i = 0;
		cpufreq_for_each_valid_entry(pos, policy->freq_table)
			freqs[i++] = pos->frequency;

		sort(freqs, count, sizeof(u32), cmp_u32_asc, NULL);
		for (i = 0; i < count; i++) {
			if (unique == 0 || freqs[i] != freqs[unique - 1])
				freqs[unique++] = freqs[i];
		}

		cl = &feas_ctx.clusters[feas_ctx.nr_clusters];
		memset(cl, 0, sizeof(*cl));
		cl->policy = policy;
		cpumask_copy(&cl->cpus, policy->related_cpus);
		cl->first_cpu = cpumask_first(&cl->cpus);
		cl->freqs = freqs;
		cl->nr_freqs = unique;
		cl->applied_max_khz = FREQ_QOS_MAX_DEFAULT_VALUE;
		cl->applied_min_khz = PM_QOS_MIN_FREQUENCY_DEFAULT_VALUE;
		cl->rescue_min_khz = (feas_ctx.nr_clusters == 0) ?
				     0 : (s32)freqs[(unique * 3) / 4];

		ret = freq_qos_add_request(&policy->constraints, &cl->max_req,
					   FREQ_QOS_MAX,
					   FREQ_QOS_MAX_DEFAULT_VALUE);
		if (ret < 0) {
			kfree(freqs);
			cl->freqs = NULL;
			cpufreq_cpu_put(policy);
			cl->policy = NULL;
			goto err_cleanup;
		}

		ret = freq_qos_add_request(&policy->constraints, &cl->min_req,
					   FREQ_QOS_MIN,
					   PM_QOS_MIN_FREQUENCY_DEFAULT_VALUE);
		if (ret < 0) {
			freq_qos_remove_request(&cl->max_req);
			kfree(freqs);
			cl->freqs = NULL;
			cpufreq_cpu_put(policy);
			cl->policy = NULL;
			goto err_cleanup;
		}

		cl->qos_active = true;
		feas_ctx.nr_clusters++;
	}

	if (feas_ctx.nr_clusters == 0)
		return -ENODEV;

	/* Monitor Big + Prime cores as render-thread bottleneck indicators */
	if (feas_ctx.nr_clusters >= 2) {
		for (i = 1; i < feas_ctx.nr_clusters; i++)
			cpumask_or(&feas_ctx.perf_cpus, &feas_ctx.perf_cpus,
				   &feas_ctx.clusters[i].cpus);
	} else {
		cpumask_copy(&feas_ctx.perf_cpus, &feas_ctx.clusters[0].cpus);
	}

	feas_build_levels_locked();
	feas_ctx.clusters_ready = true;

	pr_info("initialized %d clusters, %d asymmetric energy levels\n",
		feas_ctx.nr_clusters, feas_ctx.nr_levels);
	return 0;

err_cleanup:
	for (i = 0; i < feas_ctx.nr_clusters; i++) {
		struct feas_cluster *cl = &feas_ctx.clusters[i];

		if (cl->qos_active) {
			freq_qos_remove_request(&cl->min_req);
			freq_qos_remove_request(&cl->max_req);
			cl->qos_active = false;
		}
		kfree(cl->freqs);
		cl->freqs = NULL;
		if (cl->policy) {
			cpufreq_cpu_put(cl->policy);
			cl->policy = NULL;
		}
	}
	feas_ctx.nr_clusters = 0;
	return -ENOMEM;
}

static void feas_qos_work_fn(struct kthread_work *work)
{
	s32 target_max[FEAS_MAX_CLUSTERS];
	s32 target_min[FEAS_MAX_CLUSTERS];
	unsigned long flags;
	u64 now_ns = ktime_get_ns();
	int level, c, n;
	bool released, rescue_on, touch_on;

	feas_reap_done_fences();

	mutex_lock(&feas_ctx.qos_mutex);
	if (!feas_ctx.clusters_ready) {
		mutex_unlock(&feas_ctx.qos_mutex);
		return;
	}

	spin_lock_irqsave(&feas_ctx.lock, flags);
	n = feas_ctx.nr_clusters;
	released = !feas_ctx.enabled || feas_ctx.active_uid == 0 ||
		   feas_ctx.qos_released;
	level = clamp(feas_ctx.desired_level, 0,
		      max(0, feas_ctx.nr_levels - 1));
	rescue_on = !released && now_ns < feas_ctx.rescue_boost_until_ns;
	touch_on = !released && now_ns < feas_ctx.touch_boost_until_ns;

	if (rescue_on)
		level = 0;
	else if (touch_on && level > FEAS_TOUCH_CEILING_LEVEL)
		level = min(FEAS_TOUCH_CEILING_LEVEL, feas_ctx.nr_levels - 1);

	for (c = 0; c < n; c++) {
		target_max[c] = released ? FREQ_QOS_MAX_DEFAULT_VALUE :
				feas_ctx.levels[level].max_khz[c];
		target_min[c] = rescue_on ?
				feas_ctx.clusters[c].rescue_min_khz :
				PM_QOS_MIN_FREQUENCY_DEFAULT_VALUE;
	}
	spin_unlock_irqrestore(&feas_ctx.lock, flags);

	for (c = 0; c < n; c++) {
		struct feas_cluster *cl = &feas_ctx.clusters[c];

		if (!cl->qos_active)
			continue;
		if (cl->applied_max_khz != target_max[c]) {
			freq_qos_update_request(&cl->max_req, target_max[c]);
			cl->applied_max_khz = target_max[c];
		}
		if (cl->applied_min_khz != target_min[c]) {
			freq_qos_update_request(&cl->min_req, target_min[c]);
			cl->applied_min_khz = target_min[c];
		}
	}
	mutex_unlock(&feas_ctx.qos_mutex);
}

static enum hrtimer_restart feas_rescue_timer_fn(struct hrtimer *timer)
{
	unsigned long flags;
	u64 now_ns = ktime_get_ns();

	spin_lock_irqsave(&feas_ctx.lock, flags);
	if (!feas_ctx.enabled || feas_ctx.active_uid == 0 ||
	    feas_ctx.qos_released) {
		spin_unlock_irqrestore(&feas_ctx.lock, flags);
		return HRTIMER_NORESTART;
	}

	/*
	 * If the previous frame's GPU fence has not signaled yet, the app is
	 * stalled on GPU completion / buffer backpressure rather than CPU work.
	 */
	if (feas_ctx.latest_fence &&
	    !dma_fence_is_signaled(feas_ctx.latest_fence)) {
		spin_unlock_irqrestore(&feas_ctx.lock, flags);
		return HRTIMER_NORESTART;
	}

	feas_ctx.cur_level = max(0, feas_ctx.cur_level - 3);
	feas_ctx.desired_level = 0;
	feas_ctx.stable_down_streak = 0;
	feas_ctx.rescue_boost_until_ns = now_ns + FEAS_RESCUE_HOLD_NS;
	feas_ctx.stat_rescues++;

	hrtimer_start(&feas_ctx.rescue_clear_timer,
		      ns_to_ktime(FEAS_RESCUE_HOLD_NS), HRTIMER_MODE_REL);
	kthread_queue_work(feas_ctx.worker, &feas_ctx.qos_work);
	spin_unlock_irqrestore(&feas_ctx.lock, flags);

	return HRTIMER_NORESTART;
}

static enum hrtimer_restart feas_rescue_clear_timer_fn(struct hrtimer *timer)
{
	kthread_queue_work(feas_ctx.worker, &feas_ctx.qos_work);
	return HRTIMER_NORESTART;
}

static enum hrtimer_restart feas_idle_timer_fn(struct hrtimer *timer)
{
	unsigned long flags;

	spin_lock_irqsave(&feas_ctx.lock, flags);
	if (!feas_ctx.qos_released) {
		feas_ctx.qos_released = true;
		feas_ctx.has_prev_frame = false;
		feas_ctx.frame_dt_count = 0;
		feas_ctx.stable_down_streak = 0;
		feas_ctx.rescue_boost_until_ns = 0;
		feas_ctx.desired_level = 0;
		feas_ctx.stat_idle_releases++;
		kthread_queue_work(feas_ctx.worker, &feas_ctx.qos_work);
	}
	spin_unlock_irqrestore(&feas_ctx.lock, flags);

	return HRTIMER_NORESTART;
}

static void feas_fence_cb(struct dma_fence *fence, struct dma_fence_cb *cb)
{
	struct feas_fence_slot *slot =
		container_of(cb, struct feas_fence_slot, cb);
	u64 done_ns = ktime_get_ns();
	unsigned long flags;
	u64 start_ns, exec_ns;

	spin_lock_irqsave(&feas_ctx.lock, flags);
	start_ns = max(slot->queue_ns, feas_ctx.last_gpu_done_ns);
	exec_ns = (done_ns > start_ns) ? (done_ns - start_ns) : 0;
	if (done_ns > feas_ctx.last_gpu_done_ns)
		feas_ctx.last_gpu_done_ns = done_ns;
	feas_ctx.last_gpu_exec_ns = exec_ns;
	if (slot->state == FEAS_SLOT_PENDING)
		slot->state = FEAS_SLOT_DONE;
	spin_unlock_irqrestore(&feas_ctx.lock, flags);
}

static void feas_track_fence(int fence_fd, u64 now_ns)
{
	struct dma_fence *fence;
	struct dma_fence *old_latest = NULL;
	struct feas_fence_slot *chosen = NULL;
	unsigned long flags;
	int i, ret;

	if (fence_fd < 0)
		return;

	fence = sync_file_get_fence(fence_fd);
	if (!fence)
		return;

	if (dma_fence_is_signaled(fence)) {
		spin_lock_irqsave(&feas_ctx.lock, flags);
		old_latest = feas_ctx.latest_fence;
		feas_ctx.latest_fence = dma_fence_get(fence);
		if (now_ns > feas_ctx.last_gpu_done_ns)
			feas_ctx.last_gpu_done_ns = now_ns;
		feas_ctx.last_gpu_exec_ns = 0;
		spin_unlock_irqrestore(&feas_ctx.lock, flags);

		if (old_latest)
			dma_fence_put(old_latest);
		dma_fence_put(fence);
		return;
	}

	spin_lock_irqsave(&feas_ctx.lock, flags);
	old_latest = feas_ctx.latest_fence;
	feas_ctx.latest_fence = dma_fence_get(fence);

	for (i = 0; i < FEAS_FENCE_SLOTS; i++) {
		if (feas_ctx.fence_slots[i].state == FEAS_SLOT_FREE) {
			chosen = &feas_ctx.fence_slots[i];
			chosen->state = FEAS_SLOT_PENDING;
			chosen->queue_ns = now_ns;
			chosen->fence = dma_fence_get(fence);
			break;
		}
	}
	spin_unlock_irqrestore(&feas_ctx.lock, flags);

	if (old_latest)
		dma_fence_put(old_latest);

	if (!chosen) {
		dma_fence_put(fence);
		return;
	}

	ret = dma_fence_add_callback(fence, &chosen->cb, feas_fence_cb);
	if (ret != 0) {
		u64 done_ns = ktime_get_ns();
		struct dma_fence *slot_fence = NULL;

		spin_lock_irqsave(&feas_ctx.lock, flags);
		if (chosen->state == FEAS_SLOT_PENDING) {
			u64 start_ns = max(chosen->queue_ns,
					   feas_ctx.last_gpu_done_ns);

			feas_ctx.last_gpu_exec_ns = (done_ns > start_ns) ?
						    (done_ns - start_ns) : 0;
			if (done_ns > feas_ctx.last_gpu_done_ns)
				feas_ctx.last_gpu_done_ns = done_ns;
			slot_fence = chosen->fence;
			chosen->fence = NULL;
			chosen->state = FEAS_SLOT_FREE;
		}
		spin_unlock_irqrestore(&feas_ctx.lock, flags);

		if (slot_fence)
			dma_fence_put(slot_fence);
	}

	dma_fence_put(fence);
}

/* Sample raw idle/wall counters in process context before acquiring spinlock */
static void feas_sample_perf_cpus(struct feas_cpu_snap *out, const cpumask_t *mask)
{
	int cpu;

	for_each_cpu(cpu, mask) {
		u64 wall = 0;
		u64 idle;

		if (cpu >= FEAS_MAX_CPUS)
			break;
		idle = get_cpu_idle_time(cpu, &wall, 0);

		if (idle == (u64)-1 || wall == 0) {
			out[cpu].valid = false;
		} else {
			out[cpu].idle_us = idle;
			out[cpu].wall_us = wall;
			out[cpu].valid = true;
		}
	}
}

static u32 feas_compute_u_cpu_locked(const struct feas_cpu_snap *cur)
{
	u32 max_util = 0;
	int cpu;

	for_each_cpu(cpu, &feas_ctx.perf_cpus) {
		const struct feas_cpu_snap *prev;

		if (cpu >= FEAS_MAX_CPUS)
			break;
		prev = &feas_ctx.cpu_snaps[cpu];

		if (cur[cpu].valid && prev->valid &&
		    cur[cpu].wall_us > prev->wall_us) {
			u64 d_wall = cur[cpu].wall_us - prev->wall_us;
			u64 d_idle = (cur[cpu].idle_us > prev->idle_us) ?
				     (cur[cpu].idle_us - prev->idle_us) : 0;
			u64 d_busy = (d_wall > d_idle) ? (d_wall - d_idle) : 0;
			u32 util;

			/* Ignore tiny < 500 us intervals to avoid quantization noise */
			if (d_wall >= 500) {
				util = (u32)div64_u64(d_busy * 1000ULL, d_wall);
				if (util > 1000U)
					util = 1000U;
				if (util > max_util)
					max_util = util;
			}
		}
		feas_ctx.cpu_snaps[cpu] = cur[cpu];
	}

	return max_util;
}

static bool feas_elect_primary_locked(const struct feas_frame_info *info,
				      u64 now_ns)
{
	u64 area = (u64)info->width * (u64)info->height;
	struct feas_producer *slot = NULL;
	struct feas_producer *primary = NULL;
	int oldest_idx = 0;
	u64 oldest_ns = U64_MAX;
	int i;

	if (!info->producer_id ||
	    info->width < FEAS_MIN_DIM_PX || info->height < FEAS_MIN_DIM_PX ||
	    area < FEAS_MIN_AREA_PX)
		return false;

	/* Ignore Media/Camera layers if an EGL/Vulkan/CPU primary is active */
	if (info->api != NW_API_EGL && info->api != NW_API_CPU &&
	    feas_ctx.primary_producer_id != 0)
		return false;

	for (i = 0; i < FEAS_PRODUCER_SLOTS; i++) {
		struct feas_producer *p = &feas_ctx.producers[i];

		if (p->id == info->producer_id)
			slot = p;
		if (p->id == feas_ctx.primary_producer_id && p->id != 0)
			primary = p;
		if (p->last_ns < oldest_ns) {
			oldest_ns = p->last_ns;
			oldest_idx = i;
		}
	}

	if (!slot) {
		slot = &feas_ctx.producers[oldest_idx];
		slot->id = info->producer_id;
		slot->consecutive_frames = 0;
	} else if (info->frame_number == slot->last_frame_num) {
		/* Ignore duplicate frame numbers */
		return false;
	}

	slot->last_ns = now_ns;
	slot->last_frame_num = info->frame_number;
	slot->area = area;
	slot->api = info->api;
	if (slot->consecutive_frames < 1000U)
		slot->consecutive_frames++;

	if (feas_ctx.primary_producer_id == info->producer_id)
		return true;

	if (!primary ||
	    (now_ns - primary->last_ns) > FEAS_PRIMARY_SILENCE_NS) {
		feas_ctx.primary_producer_id = info->producer_id;
		feas_ctx.has_prev_frame = false;
		feas_ctx.frame_dt_count = 0;
		return true;
	}

	/* Allow takeover by a meaningfully larger EGL/Vulkan main surface */
	if (info->api == NW_API_EGL && slot->consecutive_frames >= 4 &&
	    (primary->api != NW_API_EGL ||
	     area * 4ULL > primary->area * 5ULL)) {
		feas_ctx.primary_producer_id = info->producer_id;
		feas_ctx.has_prev_frame = false;
		feas_ctx.frame_dt_count = 0;
		return true;
	}

	return false;
}

static void feas_update_target_fps_locked(u64 dt_ns, u32 u_cpu, u32 u_gpu)
{
	u32 bucket;

	if (feas_ctx.target_fps_override) {
		u32 ov = clamp_fps_to_ceiling(feas_ctx.target_fps_override,
					      feas_ctx.max_fps);
		feas_ctx.locked_fps = ov;
		feas_ctx.target_frame_ns = fps_to_period_ns(ov);
		return;
	}

	/*
	 * 1. Fast upward lock: if frames are arriving faster than 0.84 * T_target,
	 *    the game switched to a higher FPS cap (e.g. 60 -> 90/120 Hz).
	 */
	if (dt_ns * 100ULL < feas_ctx.target_frame_ns * 84ULL) {
		feas_ctx.fast_fps_streak++;
		if (feas_ctx.fast_fps_streak >= 3) {
			u32 higher = match_fps_bucket(dt_ns, feas_ctx.max_fps);

			if (!higher)
				higher = clamp_fps_to_ceiling(feas_ctx.max_fps,
							      feas_ctx.max_fps);
			if (higher > feas_ctx.locked_fps) {
				feas_ctx.locked_fps = higher;
				feas_ctx.target_frame_ns = fps_to_period_ns(higher);
				feas_ctx.frame_dt_count = 0;
				feas_ctx.cur_level = max(0, feas_ctx.cur_level - 4);
			}
			feas_ctx.fast_fps_streak = 0;
		}
		feas_ctx.slow_fps_streak = 0;
		return;
	}
	feas_ctx.fast_fps_streak = 0;

	/*
	 * 2. Guarded downward lock: ONLY adapt downward to a lower canonical
	 *    FPS bucket (e.g. 120 -> 60 or 60 -> 30 cutscene) when the CPU is
	 *    uncapped (Level 0) OR both CPU & GPU have clear idle sleep headroom,
	 *    guaranteeing we never mistake frequency starvation for a game cap.
	 */
	bucket = match_fps_bucket(dt_ns, feas_ctx.max_fps);
	if (bucket && bucket < feas_ctx.locked_fps &&
	    (feas_ctx.cur_level == 0 ||
	     (u_cpu < feas_ctx.budget_permille && u_gpu < 850U))) {
		if (bucket == feas_ctx.slow_bucket_fps) {
			feas_ctx.slow_fps_streak++;
			if (feas_ctx.slow_fps_streak >= 6) {
				feas_ctx.locked_fps = bucket;
				feas_ctx.target_frame_ns = fps_to_period_ns(bucket);
				feas_ctx.frame_dt_count = 0;
				feas_ctx.slow_fps_streak = 0;
			}
		} else {
			feas_ctx.slow_bucket_fps = bucket;
			feas_ctx.slow_fps_streak = 1;
		}
	} else {
		feas_ctx.slow_fps_streak = 0;
	}
}

static void feas_evaluate_frame_locked(u64 now_ns,
				       const struct feas_cpu_snap *snaps)
{
	u32 u_cpu = feas_compute_u_cpu_locked(snaps);
	u64 target_ns, dt_ns, avg_dt_ns = 0, rescue_ns;
	u32 u_gpu = 0, avg_u_cpu = 0, budget = feas_ctx.budget_permille;
	bool pure_gpu_bound;
	int prev_desired = feas_ctx.desired_level;
	int max_lvl = max(0, feas_ctx.nr_levels - 1);
	u32 i;

	feas_ctx.last_u_cpu = u_cpu;
	feas_ctx.stat_frames++;

	if (!feas_ctx.has_prev_frame) {
		feas_ctx.has_prev_frame = true;
		feas_ctx.last_frame_ns = now_ns;
		feas_ctx.qos_released = false;
		goto arm_timers;
	}

	dt_ns = (now_ns > feas_ctx.last_frame_ns) ?
		(now_ns - feas_ctx.last_frame_ns) : 0;
	feas_ctx.last_frame_ns = now_ns;

	if (dt_ns < FEAS_MIN_VALID_FRAME_NS)
		goto arm_timers;

	if (dt_ns > FEAS_MAX_VALID_FRAME_NS) {
		/* Long pause / loading hitch: reset window and uncap cleanly */
		feas_ctx.frame_dt_count = 0;
		feas_ctx.cur_level = 0;
		feas_ctx.desired_level = 0;
		feas_ctx.stable_down_streak = 0;
		feas_ctx.qos_released = false;
		goto queue_check;
	}

	target_ns = feas_ctx.target_frame_ns;
	if (target_ns > 0 && feas_ctx.last_gpu_exec_ns > 0) {
		u_gpu = (u32)div64_u64(feas_ctx.last_gpu_exec_ns * 1000ULL,
				       target_ns);
		if (u_gpu > 1200U)
			u_gpu = 1200U;
	}
	feas_ctx.last_u_gpu = u_gpu;

	feas_update_target_fps_locked(dt_ns, u_cpu, u_gpu);
	target_ns = feas_ctx.target_frame_ns;

	/* Update 5-frame interval & 3-frame CPU utilization sliding windows */
	feas_ctx.frame_dt_ring[feas_ctx.frame_dt_idx] = dt_ns;
	feas_ctx.frame_dt_idx = (feas_ctx.frame_dt_idx + 1) % FEAS_WINDOW_FRAMES;
	if (feas_ctx.frame_dt_count < FEAS_WINDOW_FRAMES)
		feas_ctx.frame_dt_count++;

	for (i = 0; i < feas_ctx.frame_dt_count; i++)
		avg_dt_ns += feas_ctx.frame_dt_ring[i];
	avg_dt_ns = div64_u64(avg_dt_ns, feas_ctx.frame_dt_count);

	feas_ctx.u_cpu_ring[feas_ctx.u_cpu_idx] = u_cpu;
	feas_ctx.u_cpu_idx = (feas_ctx.u_cpu_idx + 1) % FEAS_UTIL_WINDOW;
	if (feas_ctx.u_cpu_count < FEAS_UTIL_WINDOW)
		feas_ctx.u_cpu_count++;

	for (i = 0; i < feas_ctx.u_cpu_count; i++)
		avg_u_cpu += feas_ctx.u_cpu_ring[i];
	avg_u_cpu /= feas_ctx.u_cpu_count;

	pure_gpu_bound = (u_gpu > 900U) &&
			 (budget > 150U && u_cpu < (budget - 150U));

	/*
	 * Control Law Branch 1: Single-frame jank (> 1.15 * T_target)
	 */
	if (dt_ns * 100ULL > target_ns * 115ULL) {
		feas_ctx.stable_down_streak = 0;
		if (pure_gpu_bound) {
			feas_ctx.stat_gpu_skips++;
		} else {
			int step = 2;

			if (dt_ns * 100ULL > target_ns * 180ULL)
				step = feas_ctx.cur_level;
			else if (dt_ns * 100ULL > target_ns * 145ULL)
				step = 4;

			if (feas_ctx.cur_level > 0) {
				feas_ctx.cur_level = max(0, feas_ctx.cur_level - step);
				feas_ctx.stat_step_ups++;
			}
		}
	}
	/*
	 * Control Law Branch 2: 5-frame drift (> 1.04 * T_target) or CPU
	 * active duty exceeding latency budget margin (> budget + 12%)
	 */
	else if ((feas_ctx.frame_dt_count >= 3 &&
		  avg_dt_ns * 100ULL > target_ns * 104ULL && !pure_gpu_bound) ||
		 (avg_u_cpu > budget + 120U)) {
		feas_ctx.stable_down_streak = 0;
		if (feas_ctx.cur_level > 0) {
			feas_ctx.cur_level--;
			feas_ctx.stat_step_ups++;
		}
	}
	/*
	 * Control Law Branch 3: Guarded steady-state step-down.
	 * Halts immediately once u_cpu >= budget so frame execution duration
	 * never expands into the next VSync latch deadline.
	 */
	else if (dt_ns * 100ULL <= target_ns * 103ULL && u_cpu < budget) {
		feas_ctx.stable_down_streak++;
		if (feas_ctx.stable_down_streak >= 8) {
			feas_ctx.stable_down_streak = 0;
			if (feas_ctx.cur_level < max_lvl) {
				feas_ctx.cur_level++;
				feas_ctx.stat_step_downs++;
			}
		}
	} else {
		feas_ctx.stable_down_streak = 0;
	}

	feas_ctx.desired_level = feas_ctx.cur_level;
	feas_ctx.qos_released = false;

queue_check:
	if (feas_ctx.desired_level != prev_desired ||
	    now_ns >= feas_ctx.rescue_boost_until_ns)
		kthread_queue_work(feas_ctx.worker, &feas_ctx.qos_work);

arm_timers:
	rescue_ns = div64_u64(feas_ctx.target_frame_ns * 125ULL, 100ULL);
	hrtimer_start(&feas_ctx.rescue_timer, ns_to_ktime(rescue_ns),
		      HRTIMER_MODE_REL);
	hrtimer_start(&feas_ctx.idle_timer, ms_to_ktime(FEAS_IDLE_RELEASE_MS),
		      HRTIMER_MODE_REL);
}

static long feas_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct feas_frame_info info;
	struct feas_cpu_snap snaps[FEAS_MAX_CPUS];
	cpumask_t perf_mask;
	unsigned long flags;
	u32 caller_uid, active_uid;
	u64 now_ns;
	bool is_primary;

	if (cmd != FEAS_IOC_FRAME)
		return -ENOTTY;

	if (!READ_ONCE(feas_ctx.enabled) || !READ_ONCE(feas_ctx.clusters_ready))
		return 0;

	caller_uid = __kuid_val(current_uid());
	active_uid = READ_ONCE(feas_ctx.active_uid);
	if (!active_uid || caller_uid != active_uid)
		return -EPERM;

	if (copy_from_user(&info, (const void __user *)arg, sizeof(info)))
		return -EFAULT;

	now_ns = ktime_get_ns();
	feas_reap_done_fences();

	cpumask_copy(&perf_mask, &feas_ctx.perf_cpus);
	memset(snaps, 0, sizeof(snaps));
	feas_sample_perf_cpus(snaps, &perf_mask);

	spin_lock_irqsave(&feas_ctx.lock, flags);
	if (!feas_ctx.enabled || feas_ctx.active_uid != caller_uid) {
		spin_unlock_irqrestore(&feas_ctx.lock, flags);
		return 0;
	}
	is_primary = feas_elect_primary_locked(&info, now_ns);
	if (is_primary)
		feas_evaluate_frame_locked(now_ns, snaps);
	spin_unlock_irqrestore(&feas_ctx.lock, flags);

	if (is_primary && info.fence_fd >= 0)
		feas_track_fence(info.fence_fd, now_ns);

	return 0;
}

static const struct file_operations feas_fops = {
	.owner		= THIS_MODULE,
	.unlocked_ioctl	= feas_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= compat_ptr_ioctl,
#endif
	.llseek		= no_llseek,
};

static struct miscdevice feas_miscdev = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "feas",
	.fops	= &feas_fops,
};

/* ---------------- Sysfs Control Plane (/sys/kernel/feas/) ---------------- */

static ssize_t enable_show(struct kobject *kobj, struct kobj_attribute *attr,
			   char *buf)
{
	return sysfs_emit(buf, "%d\n", READ_ONCE(feas_ctx.enabled) ? 1 : 0);
}

static ssize_t enable_store(struct kobject *kobj, struct kobj_attribute *attr,
			    const char *buf, size_t count)
{
	unsigned long flags;
	bool val;
	int ret;

	ret = kstrtobool(buf, &val);
	if (ret)
		return ret;

	if (val) {
		mutex_lock(&feas_ctx.qos_mutex);
		ret = feas_init_clusters_locked();
		mutex_unlock(&feas_ctx.qos_mutex);
		if (ret)
			return ret;
	}

	spin_lock_irqsave(&feas_ctx.lock, flags);
	if (feas_ctx.enabled != val) {
		WRITE_ONCE(feas_ctx.enabled, val);
		feas_reset_session_locked(ktime_get_ns());
	}
	spin_unlock_irqrestore(&feas_ctx.lock, flags);

	if (!val) {
		hrtimer_cancel(&feas_ctx.rescue_timer);
		hrtimer_cancel(&feas_ctx.rescue_clear_timer);
		hrtimer_cancel(&feas_ctx.idle_timer);
	}
	kthread_queue_work(feas_ctx.worker, &feas_ctx.qos_work);
	return count;
}

static ssize_t active_uid_show(struct kobject *kobj,
			       struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(feas_ctx.active_uid));
}

static ssize_t active_uid_store(struct kobject *kobj,
				struct kobj_attribute *attr,
				const char *buf, size_t count)
{
	unsigned long flags;
	u32 uid;
	int ret;

	ret = kstrtou32(buf, 10, &uid);
	if (ret)
		return ret;

	spin_lock_irqsave(&feas_ctx.lock, flags);
	if (feas_ctx.active_uid != uid) {
		WRITE_ONCE(feas_ctx.active_uid, uid);
		feas_reset_session_locked(ktime_get_ns());
	}
	spin_unlock_irqrestore(&feas_ctx.lock, flags);

	hrtimer_cancel(&feas_ctx.rescue_timer);
	hrtimer_cancel(&feas_ctx.rescue_clear_timer);
	hrtimer_cancel(&feas_ctx.idle_timer);
	kthread_queue_work(feas_ctx.worker, &feas_ctx.qos_work);
	return count;
}

static ssize_t mode_budget_pct_show(struct kobject *kobj,
				    struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(feas_ctx.budget_permille) / 10U);
}

static ssize_t mode_budget_pct_store(struct kobject *kobj,
				     struct kobj_attribute *attr,
				     const char *buf, size_t count)
{
	unsigned long flags;
	u32 pct;
	int ret;

	ret = kstrtou32(buf, 10, &pct);
	if (ret)
		return ret;
	pct = clamp(pct, 30U, 95U);

	spin_lock_irqsave(&feas_ctx.lock, flags);
	WRITE_ONCE(feas_ctx.budget_permille, pct * 10U);
	spin_unlock_irqrestore(&feas_ctx.lock, flags);
	return count;
}

static ssize_t max_fps_show(struct kobject *kobj, struct kobj_attribute *attr,
			    char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(feas_ctx.max_fps));
}

static ssize_t max_fps_store(struct kobject *kobj, struct kobj_attribute *attr,
			     const char *buf, size_t count)
{
	unsigned long flags;
	u32 fps;
	int ret;

	ret = kstrtou32(buf, 10, &fps);
	if (ret)
		return ret;
	fps = clamp(fps, 30U, 144U);

	spin_lock_irqsave(&feas_ctx.lock, flags);
	WRITE_ONCE(feas_ctx.max_fps, fps);
	if (feas_ctx.locked_fps > fps) {
		feas_ctx.locked_fps = clamp_fps_to_ceiling(fps, fps);
		feas_ctx.target_frame_ns = fps_to_period_ns(feas_ctx.locked_fps);
	}
	spin_unlock_irqrestore(&feas_ctx.lock, flags);
	return count;
}

static ssize_t target_fps_show(struct kobject *kobj,
			       struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(feas_ctx.target_fps_override));
}

static ssize_t target_fps_store(struct kobject *kobj,
				struct kobj_attribute *attr,
				const char *buf, size_t count)
{
	unsigned long flags;
	u32 fps;
	int ret;

	ret = kstrtou32(buf, 10, &fps);
	if (ret)
		return ret;
	if (fps != 0)
		fps = clamp(fps, 30U, 144U);

	spin_lock_irqsave(&feas_ctx.lock, flags);
	WRITE_ONCE(feas_ctx.target_fps_override, fps);
	if (fps != 0) {
		u32 clamped = clamp_fps_to_ceiling(fps, feas_ctx.max_fps);

		feas_ctx.locked_fps = clamped;
		feas_ctx.target_frame_ns = fps_to_period_ns(clamped);
	}
	spin_unlock_irqrestore(&feas_ctx.lock, flags);
	return count;
}

static ssize_t touch_boost_store(struct kobject *kobj,
				 struct kobj_attribute *attr,
				 const char *buf, size_t count)
{
	unsigned long flags;
	u32 dur_ms;
	int ret;

	ret = kstrtou32(buf, 10, &dur_ms);
	if (ret)
		return ret;
	if (dur_ms == 1)
		dur_ms = FEAS_DEFAULT_TOUCH_BOOST_MS;
	else if (dur_ms > 500U)
		dur_ms = 500U;

	spin_lock_irqsave(&feas_ctx.lock, flags);
	if (feas_ctx.enabled && feas_ctx.active_uid != 0 && dur_ms > 0) {
		feas_ctx.touch_boost_until_ns =
			ktime_get_ns() + (u64)dur_ms * NSEC_PER_MSEC;
		if (feas_ctx.cur_level > FEAS_TOUCH_CEILING_LEVEL)
			feas_ctx.cur_level =
				min(FEAS_TOUCH_CEILING_LEVEL,
				    max(0, feas_ctx.nr_levels - 1));
		feas_ctx.desired_level = feas_ctx.cur_level;
		feas_ctx.stable_down_streak = 0;
		kthread_queue_work(feas_ctx.worker, &feas_ctx.qos_work);
	}
	spin_unlock_irqrestore(&feas_ctx.lock, flags);
	return count;
}

static ssize_t status_show(struct kobject *kobj, struct kobj_attribute *attr,
			   char *buf)
{
	unsigned long flags;
	ssize_t len = 0;
	bool enabled, released;
	u32 uid, locked_fps, max_fps, ov_fps, budget, u_cpu, u_gpu;
	int cur_lvl, nr_lvls, c;
	u64 primary, frames, ups, downs, skips, rescues, idles;

	mutex_lock(&feas_ctx.qos_mutex);
	spin_lock_irqsave(&feas_ctx.lock, flags);
	enabled = feas_ctx.enabled;
	released = feas_ctx.qos_released;
	uid = feas_ctx.active_uid;
	primary = feas_ctx.primary_producer_id;
	locked_fps = feas_ctx.locked_fps;
	max_fps = feas_ctx.max_fps;
	ov_fps = feas_ctx.target_fps_override;
	budget = feas_ctx.budget_permille;
	u_cpu = feas_ctx.last_u_cpu;
	u_gpu = feas_ctx.last_u_gpu;
	cur_lvl = feas_ctx.cur_level;
	nr_lvls = feas_ctx.nr_levels;
	frames = feas_ctx.stat_frames;
	ups = feas_ctx.stat_step_ups;
	downs = feas_ctx.stat_step_downs;
	skips = feas_ctx.stat_gpu_skips;
	rescues = feas_ctx.stat_rescues;
	idles = feas_ctx.stat_idle_releases;
	spin_unlock_irqrestore(&feas_ctx.lock, flags);

	len += sysfs_emit_at(buf, len,
		"enabled: %d\n"
		"active_uid: %u\n"
		"primary_producer: 0x%llx\n"
		"qos_released: %d\n"
		"locked_fps: %u (max=%u override=%u)\n"
		"level: %d / %d\n"
		"u_cpu_permille: %u (budget=%u)\n"
		"u_gpu_permille: %u\n",
		enabled ? 1 : 0, uid, primary, released ? 1 : 0,
		locked_fps, max_fps, ov_fps, cur_lvl, nr_lvls,
		u_cpu, budget, u_gpu);

	for (c = 0; c < feas_ctx.nr_clusters; c++) {
		struct feas_cluster *cl = &feas_ctx.clusters[c];

		len += sysfs_emit_at(buf, len,
			"cluster%d (cpu%d): min=%d max=%d kHz\n",
			c, cl->first_cpu,
			cl->applied_min_khz, cl->applied_max_khz);
	}

	len += sysfs_emit_at(buf, len,
		"stats: frames=%llu ups=%llu downs=%llu gpu_skips=%llu rescues=%llu idle_releases=%llu\n",
		frames, ups, downs, skips, rescues, idles);
	mutex_unlock(&feas_ctx.qos_mutex);

	return len;
}

static struct kobj_attribute attr_enable =
	__ATTR(enable, 0660, enable_show, enable_store);
static struct kobj_attribute attr_active_uid =
	__ATTR(active_uid, 0660, active_uid_show, active_uid_store);
static struct kobj_attribute attr_mode_budget_pct =
	__ATTR(mode_budget_pct, 0660, mode_budget_pct_show, mode_budget_pct_store);
static struct kobj_attribute attr_max_fps =
	__ATTR(max_fps, 0660, max_fps_show, max_fps_store);
static struct kobj_attribute attr_target_fps =
	__ATTR(target_fps, 0660, target_fps_show, target_fps_store);
static struct kobj_attribute attr_touch_boost =
	__ATTR(touch_boost, 0220, NULL, touch_boost_store);
static struct kobj_attribute attr_status =
	__ATTR(status, 0440, status_show, NULL);

static struct attribute *feas_attrs[] = {
	&attr_enable.attr,
	&attr_active_uid.attr,
	&attr_mode_budget_pct.attr,
	&attr_max_fps.attr,
	&attr_target_fps.attr,
	&attr_touch_boost.attr,
	&attr_status.attr,
	NULL,
};

static const struct attribute_group feas_attr_group = {
	.attrs = feas_attrs,
};

static int __init feas_init(void)
{
	int ret;

	memset(&feas_ctx, 0, sizeof(feas_ctx));
	mutex_init(&feas_ctx.qos_mutex);
	spin_lock_init(&feas_ctx.lock);

	feas_ctx.budget_permille = 680U;
	feas_ctx.max_fps = 120U;
	feas_ctx.locked_fps = 120U;
	feas_ctx.target_frame_ns = fps_to_period_ns(120U);
	feas_ctx.qos_released = true;

	hrtimer_init(&feas_ctx.rescue_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	feas_ctx.rescue_timer.function = feas_rescue_timer_fn;

	hrtimer_init(&feas_ctx.rescue_clear_timer, CLOCK_MONOTONIC,
		     HRTIMER_MODE_REL);
	feas_ctx.rescue_clear_timer.function = feas_rescue_clear_timer_fn;

	hrtimer_init(&feas_ctx.idle_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	feas_ctx.idle_timer.function = feas_idle_timer_fn;

	feas_ctx.worker = kthread_create_worker(0, "feas_qos");
	if (IS_ERR(feas_ctx.worker)) {
		ret = PTR_ERR(feas_ctx.worker);
		feas_ctx.worker = NULL;
		return ret;
	}
	sched_set_fifo_low(feas_ctx.worker->task);
	kthread_init_work(&feas_ctx.qos_work, feas_qos_work_fn);

	mutex_lock(&feas_ctx.qos_mutex);
	/* Best-effort early init; retries lazily on enable=1 if cpufreq not ready */
	feas_init_clusters_locked();
	mutex_unlock(&feas_ctx.qos_mutex);

	feas_ctx.kobj = kobject_create_and_add("feas", kernel_kobj);
	if (!feas_ctx.kobj) {
		ret = -ENOMEM;
		goto err_worker;
	}

	ret = sysfs_create_group(feas_ctx.kobj, &feas_attr_group);
	if (ret)
		goto err_kobj;

	ret = misc_register(&feas_miscdev);
	if (ret)
		goto err_sysfs;

	pr_info("FEAS reflex plane ready (/dev/feas, /sys/kernel/feas)\n");
	return 0;

err_sysfs:
	sysfs_remove_group(feas_ctx.kobj, &feas_attr_group);
err_kobj:
	kobject_put(feas_ctx.kobj);
err_worker:
	kthread_destroy_worker(feas_ctx.worker);
	return ret;
}

static void __exit feas_exit(void)
{
	unsigned long flags;
	struct dma_fence *latest = NULL;
	int i;

	WRITE_ONCE(feas_ctx.enabled, false);
	misc_deregister(&feas_miscdev);
	sysfs_remove_group(feas_ctx.kobj, &feas_attr_group);
	kobject_put(feas_ctx.kobj);

	hrtimer_cancel(&feas_ctx.rescue_timer);
	hrtimer_cancel(&feas_ctx.rescue_clear_timer);
	hrtimer_cancel(&feas_ctx.idle_timer);

	if (feas_ctx.worker)
		kthread_destroy_worker(feas_ctx.worker);

	/* Cleanly cancel or reap all pending/done fence callbacks */
	for (i = 0; i < FEAS_FENCE_SLOTS; i++) {
		struct feas_fence_slot *slot = &feas_ctx.fence_slots[i];
		struct dma_fence *f = NULL;

		spin_lock_irqsave(&feas_ctx.lock, flags);
		f = slot->fence;
		slot->fence = NULL;
		slot->state = FEAS_SLOT_FREE;
		spin_unlock_irqrestore(&feas_ctx.lock, flags);

		if (f) {
			dma_fence_remove_callback(f, &slot->cb);
			dma_fence_put(f);
		}
	}

	spin_lock_irqsave(&feas_ctx.lock, flags);
	latest = feas_ctx.latest_fence;
	feas_ctx.latest_fence = NULL;
	spin_unlock_irqrestore(&feas_ctx.lock, flags);
	if (latest)
		dma_fence_put(latest);

	mutex_lock(&feas_ctx.qos_mutex);
	for (i = 0; i < feas_ctx.nr_clusters; i++) {
		struct feas_cluster *cl = &feas_ctx.clusters[i];

		if (cl->qos_active) {
			freq_qos_remove_request(&cl->min_req);
			freq_qos_remove_request(&cl->max_req);
			cl->qos_active = false;
		}
		kfree(cl->freqs);
		cl->freqs = NULL;
		if (cl->policy) {
			cpufreq_cpu_put(cl->policy);
			cl->policy = NULL;
		}
	}
	feas_ctx.nr_clusters = 0;
	feas_ctx.clusters_ready = false;
	mutex_unlock(&feas_ctx.qos_mutex);
}

module_init(feas_init);
module_exit(feas_exit);

MODULE_DESCRIPTION("Frame Energy-Aware Scheduler (FEAS) Reflex Driver");
MODULE_LICENSE("GPL");
