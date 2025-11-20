#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/kernel_stat.h>

#define pr_fmt(fmt) "cpuidle_throttle: " fmt

static int sample_ms = 500;
module_param(sample_ms, int, 0444);
MODULE_PARM_DESC(sample_ms, "Sampling interval in milliseconds");

static int window_sec = 5;
module_param(window_sec, int, 0444);
MODULE_PARM_DESC(window_sec, "Sliding window size in seconds");

static int low_threshold = 30;
module_param(low_threshold, int, 0444);
MODULE_PARM_DESC(low_threshold, "Busy percentage to trigger throttling down");

static int high_threshold = 60;
module_param(high_threshold, int, 0444);
MODULE_PARM_DESC(high_threshold, "Busy percentage to trigger throttling up");

static unsigned int low_freq_khz = 600000;
module_param(low_freq_khz, uint, 0444);
MODULE_PARM_DESC(low_freq_khz, "Max frequency in kHz when throttled");

static struct task_struct *throttle_task;
static bool throttled;
static unsigned int orig_max_freq_khz;
static bool orig_max_freq_valid;

static void get_cpu_times(u64 *idle, u64 *total)
{
	int cpu;
	u64 idle_sum = 0;
	u64 total_sum = 0;
	struct kernel_cpustat kstat;

	for_each_online_cpu(cpu) {
		kcpustat_cpu_fetch(&kstat, cpu);

		idle_sum += kstat.cpustat[CPUTIME_IDLE];
		idle_sum += kstat.cpustat[CPUTIME_IOWAIT];

		total_sum += kstat.cpustat[CPUTIME_USER];
		total_sum += kstat.cpustat[CPUTIME_NICE];
		total_sum += kstat.cpustat[CPUTIME_SYSTEM];
		total_sum += kstat.cpustat[CPUTIME_IRQ];
		total_sum += kstat.cpustat[CPUTIME_SOFTIRQ];
		total_sum += kstat.cpustat[CPUTIME_STEAL];
		total_sum += kstat.cpustat[CPUTIME_IDLE];
		total_sum += kstat.cpustat[CPUTIME_IOWAIT];
	}

	*idle = idle_sum;
	*total = total_sum;
}

static void throttle_up(void)
{
	struct cpufreq_policy *policy;
	unsigned int target;

	if (!throttled || !orig_max_freq_valid)
		return;

	policy = cpufreq_cpu_get(0);
	if (!policy)
		return;

	target = orig_max_freq_khz;
	if (target < policy->min)
		target = policy->min;

	policy->max = target;
	cpufreq_update_policy(0);
	cpufreq_cpu_put(policy);

	throttled = false;
	pr_info("restored CPU max frequency to %u kHz\n", target);
}

static void throttle_down(void)
{
	struct cpufreq_policy *policy;
	unsigned int target;

	if (throttled)
		return;

	policy = cpufreq_cpu_get(0);
	if (!policy)
		return;

	if (!orig_max_freq_valid) {
		orig_max_freq_khz = policy->max;
		orig_max_freq_valid = true;
	}

	target = clamp_t(unsigned int, low_freq_khz,
			 policy->min, policy->cpuinfo.max_freq);

	policy->max = target;
	cpufreq_update_policy(0);
	cpufreq_cpu_put(policy);

	throttled = true;
	pr_info("limiting CPU max frequency to %u kHz\n", target);
}

static int idle_throttle_thread(void *data)
{
	u64 prev_idle, prev_total;
	int low_samples = 0;
	int high_samples = 0;
	int needed_samples;

	get_cpu_times(&prev_idle, &prev_total);

	while (!kthread_should_stop()) {
		int interval = sample_ms > 0 ? sample_ms : 1;
		u64 cur_idle, cur_total;
		u64 delta_idle, delta_total;
		u64 busy_pct = 0;

		needed_samples = window_sec > 0 ?
			max(1, (window_sec * 1000) / interval) : 1;

		if (msleep_interruptible(interval))
			continue;

		get_cpu_times(&cur_idle, &cur_total);

		if (cur_total < prev_total || cur_idle < prev_idle) {
			prev_idle = cur_idle;
			prev_total = cur_total;
			continue;
		}

		delta_idle = cur_idle - prev_idle;
		delta_total = cur_total - prev_total;

		prev_idle = cur_idle;
		prev_total = cur_total;

		if (!delta_total)
			continue;

		if (delta_idle > delta_total)
			delta_idle = delta_total;

		busy_pct = div64_u64((delta_total - delta_idle) * 100,
				     delta_total);

		if (busy_pct < low_threshold)
			low_samples++;
		else
			low_samples = 0;

		if (busy_pct > high_threshold)
			high_samples++;
		else
			high_samples = 0;

		if (low_samples >= needed_samples) {
			throttle_down();
			low_samples = 0;
			high_samples = 0;
		} else if (high_samples >= needed_samples) {
			throttle_up();
			low_samples = 0;
			high_samples = 0;
		}
	}

	return 0;
}

static int __init cpuidle_throttle_init(void)
{
	struct cpufreq_policy *policy;

	policy = cpufreq_cpu_get(0);
	if (policy) {
		orig_max_freq_khz = policy->max;
		orig_max_freq_valid = true;
		cpufreq_cpu_put(policy);
	} else {
		pr_warn("unable to read initial CPU0 policy\n");
	}

	throttle_task = kthread_run(idle_throttle_thread, NULL, "idle_throttle");
	if (IS_ERR(throttle_task)) {
		int ret = PTR_ERR(throttle_task);
		pr_err("failed to start worker thread (%d)\n", ret);
		throttle_task = NULL;
		return ret;
	}

	pr_info("module loaded (sample_ms=%d window_sec=%d low=%d high=%d low_freq=%u)\n",
		sample_ms, window_sec, low_threshold, high_threshold,
		low_freq_khz);

	return 0;
}

static void __exit cpuidle_throttle_exit(void)
{
	if (throttle_task) {
		kthread_stop(throttle_task);
		throttle_task = NULL;
	}

	if (throttled)
		throttle_up();

	pr_info("module unloaded\n");
}

module_init(cpuidle_throttle_init);
module_exit(cpuidle_throttle_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Custom");
MODULE_DESCRIPTION("Throttle CPU max frequency when system is idle");
