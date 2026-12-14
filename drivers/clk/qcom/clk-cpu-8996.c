// SPDX-License-Identifier: GPL-2.0
/*
 * MSM8996 boot-clock observation for Sony Tone diagnostic bring-up.
 *
 * Register topology: Sony clock-cpu-8996.c, Copyright (c) 2015-2018,
 * The Linux Foundation, from 0c295b15b6d0fb59a64e13b9e0ef2070818ef2a1.
 * Huayra fractional decoding follows clk-alpha-pll.c in this kernel.
 *
 * This driver deliberately has no CPU PLL/mux/voltage programming operations.
 * Its common read-only resource owner retains counted parent preparations.
 * Sony's ACD must leave the primary PLL BEFORE a CPR voltage transition;
 * attaching its corner tables to a generic CCF rate notifier is unsafe.
 * A coordinated rate/voltage driver is required before enabling cpufreq.
 */
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>

#include "clk-msm8996-boot.h"
#include "clk-msm8996-cpu-hw.h"
#include "clk-msm8996-cpu-native.h"
#include "clk-msm8996-cpu-power.h"

#define MSM8996_APC0_BASE_PHY		0x06400000
#define MSM8996_APC1_BASE_PHY		0x06480000
#define MSM8996_CBF_MUX_BASE_PHY	0x09a11000
#define MSM8996_CBF_PLL_BASE_PHY	0x09a20000
#define MSM8996_AUX_BASE_PHY		0x09820050
#define MSM8996_EARLY_CPU_RATE		556800000UL
#define MSM8996_EARLY_CBF_RATE		537600000UL
#define MSM8996_EARLY_ALT_RATE		307200000UL
#define MSM8996_MX_CORNER_LOW		4

struct msm8996_boot_clk {
	struct clk_hw hw;
	void __iomem *base;
	struct clk *aux;
	struct msm8996_cpu_power_port *power;
	unsigned int domain;
	bool cbf;
};

struct msm8996_cpu_dvfs_state {
	struct mutex lock;
	void __iomem *apcc[2];
	void __iomem *cbf;
	void __iomem *aux;
	struct regmap *gcc;
	struct regulator *vreg[3];
	struct regulator *dig;
	struct msm8996_cpu_hw_plans plans;
	struct msm8996_cpu_native_shared shared;
	struct msm8996_cpu_native native[3];
	struct msm8996_cpu_transaction txn[3];
	unsigned int lease_level[3][2];
	unsigned int cur_level[3];
	unsigned int cur_dig;
	bool vreg_en[3];
	bool dig_en;
	bool have_apcc;
	bool have_cbf;
	bool initialized;
	int fault;
};

static struct msm8996_cpu_dvfs_state msm8996_dvfs = {
	.lock = __MUTEX_INITIALIZER(msm8996_dvfs.lock),
};

struct msm8996_boot_snapshot {
	u32 mux, mode, l, alpha, alpha_hi, user;
	unsigned long aux;
};

static bool msm8996_boot_uses_aux(struct msm8996_boot_clk *clk, u32 mux)
{
	return clk->cbf ? (mux & 3) == 3 :
		!(mux & 3) && ((mux >> 2) & 3) == 3;
}

static int msm8996_boot_snapshot(struct msm8996_boot_clk *clk,
				 struct msm8996_boot_snapshot *state)
{
	void __iomem *base = clk->base;
	u32 mux_offset = clk->cbf ? 0x18 : 0x40;

	state->mux = readl_relaxed(base + mux_offset);
	if (msm8996_boot_uses_aux(clk, state->mux)) {
		/* Sony sys_apcsaux_clk is GPLL0 main output / 2. GCC validates
		 * the fixed root at boot; this CCF rate may remain cached and
		 * cannot detect a later firmware root change or lock loss.
		 */
		state->aux = clk_get_rate(clk->aux);
	} else if (clk->cbf ? state->mux & 3 : state->mux & 0xf) {
		if (clk->cbf)
			base += 0xf000;
		else if ((state->mux & 3) == 3)
			base += 0x100;
		state->mode = readl_relaxed(base);
		state->l = readl_relaxed(base + (clk->cbf ? 0x08 : 0x04));
		state->alpha = readl_relaxed(base + (clk->cbf ? 0x10 : 0x08));
		/* The primary Huayra fraction occupies only the low 16 bits. */
		if (clk->cbf || (state->mux & 3) == 3)
			state->alpha_hi = readl_relaxed(base +
						(clk->cbf ? 0x14 : 0x0c));
		state->user = readl_relaxed(base + (clk->cbf ? 0x18 : 0x10));
	}
	/* Order the complete sample before rechecking its selected source. */
	rmb();
	return state->mux == readl_relaxed(clk->base + mux_offset) ? 0 : -EAGAIN;
}

static unsigned long msm8996_boot_read_rate(struct clk_hw *hw,
				       unsigned long xo)
{
	struct msm8996_boot_clk *clk = container_of(hw,
					struct msm8996_boot_clk, hw);
	struct msm8996_boot_snapshot a = { }, b = { };
	u32 mux, user, alpha;
	u64 rate;
	bool main;
	int div;

	if (!xo || msm8996_boot_snapshot(clk, &a) ||
	    msm8996_boot_snapshot(clk, &b))
		return 0;
	/* A read-only observer cannot exclude firmware/power-controller writes.
	 * Reject inconsistent selected APCC/CBF PLL/mux samples. Auxiliary
	 * rates rely on GCC's fixed-root ownership and boot validation.
	 * This sampling is not a substitute for the transaction domain guard.
	 */
	if (a.mux != b.mux || a.mode != b.mode || a.l != b.l ||
	    a.alpha != b.alpha || a.alpha_hi != b.alpha_hi ||
	    a.user != b.user || a.aux != b.aux)
		return 0;
	mux = a.mux;
	if (msm8996_boot_uses_aux(clk, mux))
		return a.aux / 2;
	if (clk->cbf ? !(mux & 3) : !(mux & 0xf))
		return xo;
	if (!clk->cbf && !(mux & 3) && ((mux >> 2) & 3) != 1)
		return 0; /* Reserved SMUX input: never invent a frequency. */
	main = clk->cbf ? (mux & 3) == 2 : !(mux & 3);
	user = a.user;
	/* Original handoff accepts either SW OUTCTRL|BYPASSNL|RESET_N (7) + LOCK
	 * or HW FSM ACTIVE|LOCK|FSM (bits 31,30,20).
	 */
	if (((a.mode & (BIT(31) | BIT(30) | BIT(20))) != (BIT(31) | BIT(30) | BIT(20)) &&
	     ((a.mode & 7) != 7 || !(a.mode & BIT(31)))) ||
	    !(user & (main ? BIT(0) : BIT(3))) || (user & BIT(12)))
		return 0;
	alpha = a.alpha;
	if (clk->cbf || (mux & 3) == 3) {
		rate = (u64)xo * a.l;
		if (user & BIT(24)) {
			/* Native alpha PLL decoding keeps the high 32 fraction bits. */
			alpha >>= 8;
			alpha |= (a.alpha_hi & 0xff) << 24;
			rate += (u64)xo * alpha >> 32;
		}
	} else if (msm8996_boot_huayra_rate(xo, a.l, alpha, user, &rate))
		return 0;
	if (main) {
		div = msm8996_boot_main_div(user);
		if (div < 0)
			return 0;
		rate /= div;
	}
	return rate;
}

static bool msm8996_cpufreq_dt_enabled(void)
{
	struct device_node *np;
	bool enabled;

	np = of_find_compatible_node(NULL, NULL, "qcom,msm-cpufreq");
	if (!np)
		return false;
	enabled = of_device_is_available(np);
	of_node_put(np);
	return enabled;
}

static int msm8996_dvfs_power_enter(void *data)
{
	struct msm8996_cpu_dvfs_state *st = data;

	return READ_ONCE(st->fault);
}

static void msm8996_dvfs_power_leave(void *data)
{
	(void)data;
}

static int msm8996_dvfs_power_ready(void *data)
{
	struct msm8996_cpu_dvfs_state *st = data;

	return READ_ONCE(st->fault);
}

static int msm8996_dvfs_power_vote(void *data, unsigned int domain,
				   unsigned int lease,
				   const struct msm8996_cpu_plan *plan,
				   bool enable)
{
	struct msm8996_cpu_dvfs_state *st = data;
	unsigned int i, new_level, dig_level = 0;
	int ret;

	if (domain >= 3 || lease >= 2 || (enable && !plan))
		return -EINVAL;
	if (READ_ONCE(st->fault))
		return READ_ONCE(st->fault);

	st->lease_level[domain][lease] = enable ? plan->level : 0;
	new_level = max(st->lease_level[domain][0], st->lease_level[domain][1]);

	for (i = 0; i < 3; i++) {
		if (st->lease_level[i][0] || st->lease_level[i][1]) {
			dig_level = MSM8996_MX_CORNER_LOW;
			break;
		}
	}

	if (dig_level > st->cur_dig) {
		ret = regulator_set_voltage(st->dig, dig_level, 7);
		if (!ret && !st->dig_en) {
			ret = regulator_enable(st->dig);
			if (!ret)
				st->dig_en = true;
		}
		if (ret) {
			pr_err("msm8996-dvfs: dig level=%u vote failed: %d\n",
			       dig_level, ret);
			WRITE_ONCE(st->fault, ret);
			return ret;
		}
		st->cur_dig = dig_level;
	}

	if (new_level != st->cur_level[domain]) {
		if (new_level) {
			ret = regulator_set_voltage(st->vreg[domain],
						    new_level, INT_MAX);
			if (!ret && !st->vreg_en[domain]) {
				ret = regulator_enable(st->vreg[domain]);
				if (!ret)
					st->vreg_en[domain] = true;
			}
			if (ret) {
				pr_err("msm8996-dvfs: domain %u level=%u vote failed: %d\n",
				       domain, new_level, ret);
				WRITE_ONCE(st->fault, ret);
				return ret;
			}
		} else if (st->vreg_en[domain]) {
			ret = regulator_disable(st->vreg[domain]);
			if (ret) {
				WRITE_ONCE(st->fault, ret);
				return ret;
			}
			st->vreg_en[domain] = false;
		}
		st->cur_level[domain] = new_level;
	}

	if (dig_level < st->cur_dig && st->dig_en) {
		ret = regulator_disable(st->dig);
		if (ret) {
			WRITE_ONCE(st->fault, ret);
			return ret;
		}
		st->dig_en = false;
		st->cur_dig = 0;
	}

	return 0;
}

static const struct msm8996_cpu_native_power_ops msm8996_dvfs_power_ops = {
	.enter = msm8996_dvfs_power_enter,
	.leave = msm8996_dvfs_power_leave,
	.vote = msm8996_dvfs_power_vote,
	.ready = msm8996_dvfs_power_ready,
};

static int msm8996_cpu_dvfs_try_init(struct device *dev)
{
	static const unsigned int order[3] = { 2, 1, 0 };
	struct msm8996_cpu_native_maps maps;
	unsigned int i;
	int ret = 0;

	mutex_lock(&msm8996_dvfs.lock);
	if (msm8996_dvfs.initialized)
		goto out;
	if (!msm8996_dvfs.have_apcc || !msm8996_dvfs.have_cbf)
		goto out;

	maps = (struct msm8996_cpu_native_maps){
		.apcc = { msm8996_dvfs.apcc[0], msm8996_dvfs.apcc[1] },
		.cbf = msm8996_dvfs.cbf,
		.aux = msm8996_dvfs.aux,
		.gcc = msm8996_dvfs.gcc,
		.xo = 19200000,
	};

	ret = msm8996_cpu_native_shared_init(&msm8996_dvfs.shared, &maps,
					     &msm8996_dvfs.plans,
					     &msm8996_dvfs_power_ops,
					     &msm8996_dvfs);
	if (ret) {
		dev_err(dev, "native shared init failed: %d\n", ret);
		goto out;
	}

	for (i = 0; i < 3; i++) {
		unsigned int d = order[i];

		ret = msm8996_cpu_native_bind(&msm8996_dvfs.native[d],
					      &msm8996_dvfs.shared, d,
					      &msm8996_dvfs.txn[d]);
		if (ret) {
			dev_err(dev, "native bind domain %u failed: %d\n",
				d, ret);
			goto out;
		}
		dev_warn(dev, "bootstrapping domain %u\n", d);
		ret = msm8996_cpu_transaction_bootstrap(&msm8996_dvfs.txn[d]);
		if (ret) {
			dev_err(dev, "domain %u bootstrap failed: %d\n",
				d, ret);
			goto out;
		}
		dev_warn(dev, "domain %u bootstrapped\n", d);
	}

	smp_store_release(&msm8996_dvfs.initialized, true);
	dev_info(dev, "enabled coordinated MSM8996 CPU/CBF DVFS (speed bin %u)\n",
		 msm8996_dvfs.plans.speed_bin);
out:
	mutex_unlock(&msm8996_dvfs.lock);
	return ret;
}

static unsigned long msm8996_boot_recalc(struct clk_hw *hw,
				       unsigned long xo)
{
	struct msm8996_boot_clk *clk = container_of(hw,
					struct msm8996_boot_clk, hw);
	struct msm8996_cpu_power_port *power = READ_ONCE(clk->power);
	unsigned long rate;

	if (smp_load_acquire(&msm8996_dvfs.initialized))
		return msm8996_boot_read_rate(hw, xo);

	/* Gate before the first register/AUX access. A PM freeze is transient,
	 * while retirement/quarantine reject all new reads permanently.
	 */
	if (msm8996_cpu_power_read_begin(power, clk->domain))
		return 0;
	rate = msm8996_boot_read_rate(hw, xo);
	/* A zero/unstable readback must reach the common owner as a fault,
	 * rather than leave a stale successful sample in another domain.
	 */
	return msm8996_cpu_power_read_end(power, clk->domain, rate);
}

static long msm8996_cpu_round_rate(struct clk_hw *hw, unsigned long rate,
				   unsigned long *parent_rate)
{
	struct msm8996_boot_clk *clk = container_of(hw,
					struct msm8996_boot_clk, hw);
	const struct msm8996_cpu_hw_plans *plans = &msm8996_dvfs.plans;
	struct msm8996_cpu_plan plan;
	unsigned long max_rate;
	unsigned int d = clk->domain;
	int ret;

	(void)parent_rate;
	if (!READ_ONCE(msm8996_dvfs.have_apcc) || d >= 3 || !plans->count[d])
		return rate;

	max_rate = plans->domain[d][plans->count[d] - 1].rate;
	if (rate >= max_rate)
		return max_rate;
	if (rate <= plans->domain[d][1].rate)
		return plans->domain[d][1].rate;

	ret = msm8996_cpu_plan_lookup(plans->domain[d], plans->count[d],
				      plans->speed_bin, rate, true, &plan);
	if (ret)
		return -EINVAL;
	return plan.rate;
}

static int msm8996_cpu_set_rate(struct clk_hw *hw, unsigned long rate,
				unsigned long parent_rate)
{
	struct msm8996_boot_clk *clk = container_of(hw,
					struct msm8996_boot_clk, hw);

	(void)parent_rate;
	if (!smp_load_acquire(&msm8996_dvfs.initialized))
		return -EPROBE_DEFER;

	return msm8996_cpu_transaction_set_rate(&msm8996_dvfs.txn[clk->domain],
						rate);
}

static const struct clk_ops msm8996_boot_ops = {
	.recalc_rate = msm8996_boot_recalc,
};

static const struct clk_ops msm8996_cpu_ops = {
	.recalc_rate = msm8996_boot_recalc,
	.round_rate = msm8996_cpu_round_rate,
	.set_rate = msm8996_cpu_set_rate,
};

static struct regmap *msm8996_cpu_gcc_regmap(struct device *dev)
{
	struct of_phandle_args spec;
	struct platform_device *gcc_pdev;
	struct regmap *map;
	int ret;

	ret = of_parse_phandle_with_args(dev->of_node, "clocks",
					 "#clock-cells", 1, &spec);
	if (ret)
		return ERR_PTR(ret);
	gcc_pdev = of_find_device_by_node(spec.np);
	of_node_put(spec.np);
	if (!gcc_pdev)
		return ERR_PTR(-EPROBE_DEFER);
	map = dev_get_regmap(&gcc_pdev->dev, NULL);
	put_device(&gcc_pdev->dev);
	return map ? map : ERR_PTR(-EPROBE_DEFER);
}

static ssize_t cpu_power_state_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	(void)attr;
	return msm8996_cpu_power_format(dev_get_drvdata(dev), buf, PAGE_SIZE);
}
static DEVICE_ATTR_RO(cpu_power_state);

static struct attribute *msm8996_cpu_power_attrs[] = {
	&dev_attr_cpu_power_state.attr,
	NULL,
};

static const struct attribute_group msm8996_cpu_power_group = {
	.attrs = msm8996_cpu_power_attrs,
};

static int msm8996_boot_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct clk_hw_onecell_data *data;
	struct msm8996_boot_clk *clks;
	struct clk_init_data init = { };
	struct msm8996_cpu_hw_plans plans;
	const struct msm8996_cpu_hw_plans *selected = NULL;
	struct msm8996_cpu_power_port *power;
	const char *parent;
	struct clk *xo, *aux;
	struct resource *res;
	void __iomem *base;
	unsigned int i, count;
	struct regulator *vreg[3] = { }, *dig = NULL;
	struct regmap *gcc_map = NULL;
	void __iomem *aux_base = NULL;
	struct msm8996_cpu_hw_plans *stored_plans;
	bool cbf = of_device_is_compatible(dev->of_node, "qcom,msm8996-cbf");
	bool dvfs_enabled = msm8996_cpufreq_dt_enabled();
	int ret;

	ret = msm8996_cpu_power_probe_status();
	if (ret)
		return ret;
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < (cbf ? 0xf038 : 0x80118))
		return -EINVAL;
	base = devm_ioremap_resource(dev, res);
	if (IS_ERR(base))
		return PTR_ERR(base);
	xo = devm_clk_get(dev, "xo");
	if (IS_ERR(xo))
		return PTR_ERR(xo);
	if (!clk_get_rate(xo))
		return -EINVAL;
	/* GCC owns the fixed critical GPLL0 root. Resolve it before registering
	 * clocks; the common resource owner below retains counted parent
	 * preparations without programming a CPU PLL or a CPU voltage vote.
	 */
	aux = devm_clk_get(dev, "aux");
	if (IS_ERR(aux))
		return PTR_ERR(aux);
	if (!cbf && of_property_read_bool(dev->of_node, "nvmem-cells")) {
		ret = msm8996_cpu_hw_read_plans(dev, &plans);
		if (ret)
			return ret;
		selected = &plans;
		if (!dvfs_enabled)
			dev_info(dev, "QFPROM CPU speed bin %u; CPU writes remain gated\n",
				 plans.speed_bin);
	}
	if (!cbf && dvfs_enabled) {
		if (!selected)
			return -EINVAL;
		vreg[0] = devm_regulator_get(dev, "vdd-pwrcl");
		if (IS_ERR(vreg[0]))
			return PTR_ERR(vreg[0]);
		vreg[1] = devm_regulator_get(dev, "vdd-perfcl");
		if (IS_ERR(vreg[1]))
			return PTR_ERR(vreg[1]);
		vreg[2] = devm_regulator_get(dev, "vdd-cbf");
		if (IS_ERR(vreg[2]))
			return PTR_ERR(vreg[2]);
		dig = devm_regulator_get(dev, "vdd-dig");
		if (IS_ERR(dig))
			return PTR_ERR(dig);
		gcc_map = msm8996_cpu_gcc_regmap(dev);
		if (IS_ERR(gcc_map))
			return PTR_ERR(gcc_map);
		aux_base = devm_ioremap(dev, MSM8996_AUX_BASE_PHY, sizeof(u32));
		if (!aux_base)
			return -ENOMEM;
	}
	parent = __clk_get_name(xo);
	count = cbf ? 1 : 2;
	data = devm_kzalloc(dev, sizeof(*data) + count * sizeof(data->hws[0]),
			   GFP_KERNEL);
	clks = devm_kcalloc(dev, count, sizeof(*clks), GFP_KERNEL);
	if (!data || !clks)
		return -ENOMEM;
	data->num = count;
	for (i = 0; i < count; i++) {
		init.name = cbf ? "cbf_boot_clk" :
				 (i ? "perfcl_boot_clk" : "pwrcl_boot_clk");
		init.ops = dvfs_enabled ? &msm8996_cpu_ops : &msm8996_boot_ops;
		init.flags = CLK_GET_RATE_NOCACHE;
		init.parent_names = &parent;
		init.num_parents = 1;
		clks[i].hw.init = &init;
		clks[i].base = base + i * 0x80000;
		clks[i].cbf = cbf;
		clks[i].aux = aux;
		clks[i].domain = cbf ? 2 : i;
		ret = devm_clk_hw_register(dev, &clks[i].hw);
		if (ret)
			return ret;
		if (!clk_hw_get_rate(&clks[i].hw)) {
			ret = msm8996_cpu_power_probe_status();
			return ret ? ret : -EINVAL;
		}
		data->hws[i] = &clks[i].hw;
	}
	power = msm8996_cpu_power_attach(dev, cbf, xo, aux, selected);
	if (IS_ERR(power))
		return PTR_ERR(power);
	if (power) {
		/* Added after hw registration: retirement/drain runs before hw,
		 * maps and plans are released by devres on every unwind path.
		 */
		ret = devm_add_action_or_reset(dev, msm8996_cpu_power_retire, power);
		if (ret)
			return ret;
		for (i = 0; i < count; i++) {
			WRITE_ONCE(clks[i].power, power);
			if (!clk_hw_get_rate(&clks[i].hw))
				return -EINVAL;
		}
		dev_set_drvdata(dev, power);
		ret = devm_device_add_group(dev, &msm8996_cpu_power_group);
		if (ret)
			return ret;
	}
	if (dvfs_enabled) {
		mutex_lock(&msm8996_dvfs.lock);
		if (cbf) {
			msm8996_dvfs.cbf = base;
			msm8996_dvfs.have_cbf = true;
		} else {
			msm8996_dvfs.apcc[0] = base;
			msm8996_dvfs.apcc[1] = base + 0x80000;
			msm8996_dvfs.aux = aux_base;
			msm8996_dvfs.gcc = gcc_map;
			for (i = 0; i < 3; i++)
				msm8996_dvfs.vreg[i] = vreg[i];
			msm8996_dvfs.dig = dig;
			stored_plans = &msm8996_dvfs.plans;
			stored_plans->speed_bin = plans.speed_bin;
			for (i = 0; i < 3; i++) {
				stored_plans->domain[i] = plans.domain[i];
				stored_plans->count[i] = plans.count[i];
			}
			smp_store_release(&msm8996_dvfs.have_apcc, true);
		}
		mutex_unlock(&msm8996_dvfs.lock);
		ret = msm8996_cpu_dvfs_try_init(dev);
		if (ret)
			return ret;
	}
	ret = devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get, data);
	if (!ret) {
		for (i = 0; i < count; i++)
			dev_info(dev, "firmware clock[%zu]: %lu MHz\n", i,
				 clk_hw_get_rate(&clks[i].hw) / 1000000);
		if (!dvfs_enabled)
			dev_info(dev, "observing firmware clocks; DVFS is unavailable\n");
	}
	return ret;
}

static bool msm8996_poll_mask(void __iomem *reg, u32 mask, u32 want)
{
	unsigned int i;

	for (i = 0; i < 250; i++) {
		if ((readl_relaxed(reg) & mask) == want) {
			udelay(1);
			if ((readl_relaxed(reg) & mask) == want)
				return true;
		}
		udelay(2);
	}
	return false;
}

static bool msm8996_early_init_primary(void __iomem *base, bool cbf, u32 l_val)
{
	void __iomem *mode_reg = base;

	writel_relaxed(BIT(8) | BIT(0) | BIT(3), base + (cbf ? 0x18 : 0x10));
	writel_relaxed(0, base + (cbf ? 0x10 : 0x08));
	if (cbf)
		writel_relaxed(0, base + 0x14);
	writel_relaxed(0x200d4828, base + (cbf ? 0x20 : 0x18));
	writel_relaxed(0x6, base + (cbf ? 0x24 : 0x1c));
	writel_relaxed(0x1c000000, base + (cbf ? 0x30 : 0x20));
	writel_relaxed(0x00004000, base + (cbf ? 0x34 : 0x24));
	writel_relaxed(l_val, base + (cbf ? 0x08 : 0x04));
	mb();

	writel_relaxed(0x00118000, mode_reg);
	mb();
	udelay(50);

	return msm8996_poll_mask(mode_reg, BIT(31) | BIT(30) | BIT(20),
				 BIT(31) | BIT(30) | BIT(20));
}

static bool msm8996_early_init_alt(void __iomem *alt_base, u32 l_val)
{
	u32 val;

	writel_relaxed(0x4001051b, alt_base + 0x18);
	writel_relaxed((3U << 20) | BIT(8) | 0x9, alt_base + 0x10);
	val = readl_relaxed(alt_base + 0x14) & ~BIT(11);
	writel_relaxed(val, alt_base + 0x14);
	writel_relaxed(0, alt_base + 0x08);
	writel_relaxed(0, alt_base + 0x0c);
	writel_relaxed(l_val, alt_base + 0x04);
	mb();

	writel_relaxed(0x00118000, alt_base);
	mb();
	udelay(50);

	return msm8996_poll_mask(alt_base, BIT(31) | BIT(30) | BIT(20),
				 BIT(31) | BIT(30) | BIT(20));
}

static int __init msm8996_cpu_early_init(void)
{
	void __iomem *apc0, *apc1, *cbf_mux, *cbf_pll, *aux;
	u32 val;
	bool pwr_ok, perf_ok, cbf_ok, alt0_ok, alt1_ok;

	if (!msm8996_cpufreq_dt_enabled())
		return 0;

	apc0 = ioremap(MSM8996_APC0_BASE_PHY, SZ_4K);
	apc1 = ioremap(MSM8996_APC1_BASE_PHY, SZ_4K);
	cbf_mux = ioremap(MSM8996_CBF_MUX_BASE_PHY, SZ_4K);
	cbf_pll = ioremap(MSM8996_CBF_PLL_BASE_PHY, SZ_4K);
	aux = ioremap(MSM8996_AUX_BASE_PHY, SZ_4K);
	if (!apc0 || !apc1 || !cbf_mux || !cbf_pll || !aux) {
		pr_err("msm8996-cpu-early: ioremap failed\n");
		goto unmap;
	}

	/* Set sys_apcsaux_clk = GPLL0 / 2 (300 MHz). */
	val = readl_relaxed(aux);
	val = (val & ~GENMASK(17, 16)) | BIT(16);
	writel_relaxed(val, aux);
	mb();
	udelay(5);

	/* Park APC0, APC1 and CBF safely on GPLL0/2 before reprogramming PLLs. */
	writel_relaxed(0x0c, apc1 + 0x40);
	writel_relaxed(0x0c, apc0 + 0x40);
	writel_relaxed(0x03, cbf_mux + 0x18);
	mb();
	udelay(5);

	/* Select GPLL0/2 as auto clock-selection always-on fallback source. */
	writel_relaxed((readl_relaxed(apc0 + 0x40) & ~GENMASK(5, 4)) | (3 << 4),
		       apc0 + 0x40);
	writel_relaxed((readl_relaxed(apc1 + 0x40) & ~GENMASK(5, 4)) | (3 << 4),
		       apc1 + 0x40);
	writel_relaxed((readl_relaxed(cbf_mux + 0x18) & ~GENMASK(5, 4)) | (3 << 4),
		       cbf_mux + 0x18);

	/* Put all 5 CPU/CBF PLLs into reset before re-initializing v3 config. */
	writel_relaxed(0, apc0 + 0x100);
	writel_relaxed(0, apc1 + 0x100);
	writel_relaxed(0, apc0);
	writel_relaxed(0, apc1);
	writel_relaxed(0, cbf_pll);
	mb();
	udelay(10);

	/* Primary PLLs feed /2 MAIN outputs below 595.2 MHz, so VCO = 2 * rate. */
	pwr_ok = msm8996_early_init_primary(apc0, false,
					    (MSM8996_EARLY_CPU_RATE * 2) / 19200000);
	perf_ok = msm8996_early_init_primary(apc1, false,
					     (MSM8996_EARLY_CPU_RATE * 2) / 19200000);
	cbf_ok = msm8996_early_init_primary(cbf_pll, true,
					    (MSM8996_EARLY_CBF_RATE * 2) / 19200000);
	alt0_ok = msm8996_early_init_alt(apc0 + 0x100,
					 MSM8996_EARLY_ALT_RATE / 19200000);
	alt1_ok = msm8996_early_init_alt(apc1 + 0x100,
					 MSM8996_EARLY_ALT_RATE / 19200000);

	writel_relaxed(readl_relaxed(apc0 + 0x44) | BIT(8), apc0 + 0x44);
	writel_relaxed(readl_relaxed(apc1 + 0x44) | BIT(8), apc1 + 0x44);
	writel_relaxed(readl_relaxed(cbf_mux + 0x18) | BIT(6), cbf_mux + 0x18);
	mb();
	udelay(5);

	if (pwr_ok)
		writel_relaxed(0x34, apc0 + 0x40);
	if (perf_ok)
		writel_relaxed(0x34, apc1 + 0x40);
	if (cbf_ok)
		writel_relaxed((readl_relaxed(cbf_mux + 0x18) & ~0x3U) | 0x2U,
			       cbf_mux + 0x18);
	mb();
	udelay(5);

	pr_info("msm8996-cpu-early: pwr=%d perf=%d cbf=%d alt=(%d,%d) modes=(0x%x,0x%x,0x%x)\n",
		pwr_ok, perf_ok, cbf_ok, alt0_ok, alt1_ok,
		readl_relaxed(apc0), readl_relaxed(apc1), readl_relaxed(cbf_pll));

unmap:
	if (aux)
		iounmap(aux);
	if (cbf_pll)
		iounmap(cbf_pll);
	if (cbf_mux)
		iounmap(cbf_mux);
	if (apc1)
		iounmap(apc1);
	if (apc0)
		iounmap(apc0);
	return 0;
}
early_initcall(msm8996_cpu_early_init);

static int __maybe_unused msm8996_boot_suspend(struct device *dev)
{
	return msm8996_cpu_power_suspend(dev_get_drvdata(dev));
}

static int __maybe_unused msm8996_boot_resume(struct device *dev)
{
	return msm8996_cpu_power_resume(dev_get_drvdata(dev));
}

static const struct of_device_id msm8996_boot_match[] = {
	{ .compatible = "qcom,apcc-msm8996" },
	{ .compatible = "qcom,msm8996-apcc" },
	{ .compatible = "qcom,msm8996-cbf" },
	{ }
};
MODULE_DEVICE_TABLE(of, msm8996_boot_match);

static const struct dev_pm_ops msm8996_boot_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(msm8996_boot_suspend, msm8996_boot_resume)
};

static struct platform_driver msm8996_boot_driver = {
	.probe = msm8996_boot_probe,
	.driver = {
		.name = "msm8996-boot-clock",
		.of_match_table = msm8996_boot_match,
		.suppress_bind_attrs = true,
		.pm = &msm8996_boot_pm_ops,
	},
};
builtin_platform_driver(msm8996_boot_driver);
MODULE_DESCRIPTION("MSM8996 read-only firmware APCC/CBF clocks");
MODULE_LICENSE("GPL v2");
