/*
 * Obtain energy cost data from DT and populate relevant scheduler data
 * structures.
 *
 * Copyright (C) 2015 ARM Ltd.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */
#define pr_fmt(fmt) "sched-energy: " fmt

#define DEBUG

#include <linux/gfp.h>
#include <linux/of.h>
#include <linux/printk.h>
#include <linux/sched.h>
#include <linux/sched_energy.h>
#include <linux/stddef.h>
#include <linux/cpu.h>
#include <linux/pm_opp.h>
#include <linux/platform_device.h>
#include <linux/kernel.h>
#include <asm/topology.h>

#include "sched.h"

struct sched_group_energy *sge_array[NR_CPUS][NR_SD_LEVELS];

static void free_resources(void)
{
	int cpu, sd_level;
	struct sched_group_energy *sge;

	for_each_possible_cpu(cpu) {
		for_each_possible_sd_level(sd_level) {
			sge = sge_array[cpu][sd_level];
			if (sge) {
				kfree(sge->cap_states);
				kfree(sge->idle_states);
				kfree(sge);
			}
		}
	}
}

static const unsigned int fallback_little_freqs[] = {
	208000, 343000, 449000, 546000, 676000, 757000,
	839000, 902000, 1014000, 1144000, 1248000, 1352000,
	1482000, 1586000,
};

static const unsigned int fallback_big_freqs[] = {
	728000, 936000, 1144000, 1352000, 1560000, 1664000,
	1768000, 1872000, 1976000, 2080000, 2184000,
};

static unsigned int fallback_power(unsigned int freq, unsigned int max_freq,
				   unsigned int base, unsigned int max_power)
{
	u64 r = ((u64)freq << 10) / max_freq;
	u64 r2 = (r * r) >> 10;

	return base + (unsigned int)(((u64)(max_power - base) * r2) >> 10);
}

static int fallback_alloc_sge(int cpu, int sd_level, int big)
{
	const unsigned int *freqs = big ? fallback_big_freqs : fallback_little_freqs;
	int nfreqs = big ? ARRAY_SIZE(fallback_big_freqs) :
			   ARRAY_SIZE(fallback_little_freqs);
	unsigned int max_freq = freqs[nfreqs - 1];
	unsigned int base = big ? 30 : 20;
	unsigned int max_power = big ? 1100 : 450;
	unsigned int max_eff = 5035;
	unsigned long eff = arch_get_cpu_efficiency(cpu);
	unsigned long max_cap;
	struct capacity_state *cap_states;
	struct idle_state *idle_states;
	struct sched_group_energy *sge;
	int i;

	max_cap = DIV_ROUND_UP(SCHED_CAPACITY_SCALE * max_freq, 2184000);
	max_cap = DIV_ROUND_UP(max_cap * eff, max_eff);

	sge = kcalloc(1, sizeof(*sge), GFP_NOWAIT);
	cap_states = kcalloc(nfreqs, sizeof(*cap_states), GFP_NOWAIT);
	idle_states = kcalloc(3, sizeof(*idle_states), GFP_NOWAIT);
	if (!sge || !cap_states || !idle_states) {
		kfree(sge); kfree(cap_states); kfree(idle_states);
		return -ENOMEM;
	}

	for (i = 0; i < nfreqs; i++) {
		cap_states[i].frequency = freqs[i];
		cap_states[i].cap = DIV_ROUND_UP(max_cap * freqs[i], max_freq);
		cap_states[i].power = fallback_power(freqs[i], max_freq,
						     base, max_power);
	}

	idle_states[0].power = big ? 130 : 80;
	idle_states[1].power = big ? 70 : 40;
	idle_states[2].power = big ? 30 : 20;

	sge->nr_cap_states = nfreqs;
	sge->cap_states = cap_states;
	sge->nr_idle_states = 3;
	sge->idle_states = idle_states;
	sge_array[cpu][sd_level] = sge;
	return 0;
}

static void init_sched_energy_fallback(void)
{
	int cpu, ret;

	for_each_possible_cpu(cpu) {
		int big = arch_get_cpu_efficiency(cpu) >= 4096;
		ret = fallback_alloc_sge(cpu, SD_LEVEL0, big);
		if (ret)
			goto out;
		ret = fallback_alloc_sge(cpu, SD_LEVEL1, big);
		if (ret)
			goto out;
	}
	pr_info("Sched-energy-costs: installed built-in A30 fallback model\n");
	return;
out:
	pr_warn("Sched-energy-costs: fallback allocation failed\n");
	free_resources();
}

void init_sched_energy_costs(void)
{
	struct device_node *cn, *cp;
	struct capacity_state *cap_states;
	struct idle_state *idle_states;
	struct sched_group_energy *sge;
	const struct property *prop;
	int sd_level, i, nstates, cpu;
	const __be32 *val;
	bool have_dt_energy = of_have_populated_dt();

	if (have_dt_energy) {
		for_each_possible_cpu(cpu) {
			cn = of_get_cpu_node(cpu, NULL);
			if (!cn || !of_find_property(cn, "sched-energy-costs", NULL)) {
				pr_info("CPU%d has no sched-energy-costs in DT; using built-in A30 energy model\n", cpu);
				have_dt_energy = false;
				break;
			}
		}
	}
	if (!have_dt_energy) {
		init_sched_energy_fallback();
		return;
	}

	for_each_possible_cpu(cpu) {
		cn = of_get_cpu_node(cpu, NULL);
		if (!cn) {
			pr_warn("CPU device node missing for CPU %d\n", cpu);
			return;
		}

		if (!of_find_property(cn, "sched-energy-costs", NULL)) {
			pr_warn("CPU device node has no sched-energy-costs\n");
			return;
		}

		for_each_possible_sd_level(sd_level) {
			cp = of_parse_phandle(cn, "sched-energy-costs", sd_level);
			if (!cp)
				break;

			prop = of_find_property(cp, "busy-cost-data", NULL);
			if (!prop || !prop->value) {
				pr_warn("No busy-cost data, skipping sched_energy init\n");
				goto out;
			}

			sge = kcalloc(1, sizeof(struct sched_group_energy),
				      GFP_NOWAIT);

			nstates = (prop->length / sizeof(u32)) / 2;
			cap_states = kcalloc(nstates,
					     sizeof(struct capacity_state),
					     GFP_NOWAIT);

			for (i = 0, val = prop->value; i < nstates; i++) {
				cap_states[i].cap = SCHED_CAPACITY_SCALE;
				cap_states[i].frequency = be32_to_cpup(val++);
				cap_states[i].power = be32_to_cpup(val++);
			}

			sge->nr_cap_states = nstates;
			sge->cap_states = cap_states;

			prop = of_find_property(cp, "idle-cost-data", NULL);
			if (!prop || !prop->value) {
				pr_warn("No idle-cost data, skipping sched_energy init\n");
				goto out;
			}

			nstates = (prop->length / sizeof(u32));
			idle_states = kcalloc(nstates,
					      sizeof(struct idle_state),
					      GFP_NOWAIT);

			for (i = 0, val = prop->value; i < nstates; i++)
				idle_states[i].power = be32_to_cpup(val++);

			sge->nr_idle_states = nstates;
			sge->idle_states = idle_states;

			sge_array[cpu][sd_level] = sge;
		}
	}

	pr_info("Sched-energy-costs installed from DT\n");
	return;

out:
	free_resources();
}

static int sched_energy_probe(struct platform_device *pdev)
{
	unsigned long max_freq = 0;
	int max_efficiency = INT_MIN;
	int cpu;
	unsigned long *max_frequencies = NULL;
	int ret;

	if (!sched_feat(ENERGY_AWARE))
		return 0;

	max_frequencies = kmalloc_array(nr_cpu_ids, sizeof(unsigned long),
					GFP_KERNEL);
	if (!max_frequencies) {
		ret = -ENOMEM;
		goto exit;
	}

	/*
	 * Find system max possible frequency and max frequencies for each
	 * CPUs.
	 */
	for_each_possible_cpu(cpu) {
		struct device *cpu_dev;
		struct dev_pm_opp *opp;
		int efficiency = arch_get_cpu_efficiency(cpu);

		max_efficiency = max(efficiency, max_efficiency);

		cpu_dev = get_cpu_device(cpu);
		if (IS_ERR_OR_NULL(cpu_dev)) {
			if (!cpu_dev)
				ret = -EINVAL;
			else
				ret = PTR_ERR(cpu_dev);
			goto exit;
		}

		max_frequencies[cpu] = ULONG_MAX;

		rcu_read_lock();
		opp = dev_pm_opp_find_freq_floor(cpu_dev,
						 &max_frequencies[cpu]);
		if (IS_ERR_OR_NULL(opp)) {
			if (!opp || PTR_ERR(opp) == -ENODEV)
				ret = -EPROBE_DEFER;
			else
				ret = PTR_ERR(opp);
			goto exit_rcu_unlock;
		}
		rcu_read_unlock();

		/* Convert HZ to KHZ */
		max_frequencies[cpu] /= 1000;
		max_freq = max(max_freq, max_frequencies[cpu]);
	}

	/* update capacity in energy model */
	for_each_possible_cpu(cpu) {
		unsigned long cpu_max_cap;
		struct sched_group_energy *sge_l0, *sge;
		int efficiency = arch_get_cpu_efficiency(cpu);

		cpu_max_cap = DIV_ROUND_UP(SCHED_CAPACITY_SCALE *
					   max_frequencies[cpu], max_freq);
		cpu_max_cap = DIV_ROUND_UP(cpu_max_cap * efficiency,
					   max_efficiency);

		/*
		 * All the cap_states have same frequency table so use
		 * SD_LEVEL0's.
		 */
		sge_l0 = sge_array[cpu][SD_LEVEL0];
		if (sge_l0 && sge_l0->nr_cap_states > 0) {
			int i;

			for (i = 0; i < sge_l0->nr_cap_states; i++) {
				int sd_level;
				unsigned long freq, cap;

				/*
				 * Energy model can contain more frequency
				 * steps than actual for multiple speedbin
				 * support. Ceil the max capacity with actual
				 * one.
				 */
				freq = min(sge_l0->cap_states[i].frequency,
					   max_frequencies[cpu]);
				cap = DIV_ROUND_UP(cpu_max_cap * freq,
						   max_frequencies[cpu]);

				for_each_possible_sd_level(sd_level) {
					sge = sge_array[cpu][sd_level];
					if (!sge)
						break;
					sge->cap_states[i].cap = cap;
				}

				dev_dbg(&pdev->dev,
					"cpu=%d freq=%ld cap=%ld power_d0=%ld\n",
					cpu, freq, sge_l0->cap_states[i].cap,
					sge_l0->cap_states[i].power);
			}
		}

		dev_dbg(&pdev->dev,
			"cpu=%d efficiency=%d max_frequency=%ld max_efficiency=%d cpu_max_capacity=%ld\n",
			cpu, efficiency, max_frequencies[cpu], max_efficiency,
			cpu_max_cap);

		arch_update_cpu_capacity(cpu);
	}

	kfree(max_frequencies);

	dev_info(&pdev->dev, "Sched-energy-costs capacity updated\n");
	return 0;

exit_rcu_unlock:
	rcu_read_unlock();

exit:
	if (ret != -EPROBE_DEFER)
		dev_err(&pdev->dev, "error=%d\n", ret);

	kfree(max_frequencies);
	return ret;
}

static const struct of_device_id of_sched_energy_dt[] = {
	{
		.compatible = "sched-energy",
	},
	{ }
};

static struct platform_driver energy_driver = {
	.driver = {
		.name = "sched-energy",
		.of_match_table = of_sched_energy_dt,
	},
	.probe = sched_energy_probe,
};

static int __init sched_energy_init(void)
{
	return platform_driver_register(&energy_driver);
}
subsys_initcall(sched_energy_init);
