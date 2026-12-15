// SPDX-License-Identifier: GPL-2.0-only
/* Infinix X676C EDO ILI7835, command mode. No fallback power sequence. */
#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <drm/drm_connector.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <mtk_panel_ext.h>

struct ili7835 {
	struct drm_panel panel;
	struct drm_display_mode mode;
	struct mipi_dsi_device *dsi;
	struct backlight_device *backlight;
	struct gpio_desc *reset, *bias;
	const u8 *on, *off;
	int on_len, off_len;
	struct mutex lock;
	bool prepared;
	bool enabled;
	u32 doze_enter_ms;
};

/* Records: opcode, delay in ms, payload length, payload.
 * 0 = DCS packet, 1 = reset level, 2 = bias level, 3 = generic packet.
 * Validate both sequences before taking control of either GPIO.
 */
static int ili7835_sequence(struct ili7835 *ctx, const u8 *p, int len,
			    bool run, bool drain_on_err)
{
	int err = 0;

	if (!p || len <= 0)
		return -EINVAL;
	while (len) {
		ssize_t ret;
		int n;

		if (len < 3)
			return -EINVAL;
		n = p[2];
		if (!n || n > len - 3 || p[0] > 3 ||
		    ((p[0] == 1 || p[0] == 2) && (n != 1 || p[3] > 1)))
			return -EINVAL;
		if (run) {
			if (p[0] == 0 || p[0] == 3) {
				if (!err) {
					if (p[0] == 3)
						ret = mipi_dsi_generic_write(ctx->dsi, p + 3, n);
					else
						ret = mipi_dsi_dcs_write_buffer(ctx->dsi, p + 3, n);
					if (ret < 0) {
						if (!drain_on_err)
							return ret;
						err = ret;
					}
				}
			} else {
				ret = gpiod_direction_output(p[0] == 1 ? ctx->reset :
							     ctx->bias, p[3]);
				if (ret && !err) {
					if (!drain_on_err)
						return ret;
					err = ret;
				}
			}
			if (p[1])
				fsleep(p[1] * 1000);
		}
		len -= 3 + n;
		p += 3 + n;
	}
	return err;
}

static int ili7835_power_off(struct ili7835 *ctx)
{
	/* Complete drain delays and bias power-off even if a DSI write fails. */
	int ret = ili7835_sequence(ctx, ctx->off, ctx->off_len, true, true);

	gpiod_direction_output(ctx->bias, 0);
	if (ret)
		dev_warn(&ctx->dsi->dev, "off sequence DSI error %d\n", ret);
	return ret;
}

static int ili7835_prepare(struct drm_panel *panel)
{
	struct ili7835 *ctx = container_of(panel, struct ili7835, panel);
	int ret;

	mutex_lock(&ctx->lock);
	if (ctx->prepared) {
		mutex_unlock(&ctx->lock);
		return 0;
	}
	ret = ili7835_sequence(ctx, ctx->on, ctx->on_len, true, false);
	if (ret) {
		ili7835_power_off(ctx);
		ctx->prepared = false;
		ctx->enabled = false;
	} else {
		ctx->prepared = true;
	}
	mutex_unlock(&ctx->lock);
	return ret;
}

static int ili7835_unprepare(struct drm_panel *panel)
{
	struct ili7835 *ctx = container_of(panel, struct ili7835, panel);

	mutex_lock(&ctx->lock);
	if (!ctx->prepared && !panel->prepared) {
		mutex_unlock(&ctx->lock);
		return 0;
	}
	ili7835_power_off(ctx);
	ctx->prepared = false;
	ctx->enabled = false;
	mutex_unlock(&ctx->lock);
	/* Always return 0 after rail-off so drm_panel_unprepare() clears
	 * panel->prepared and the next prepare() re-initializes the panel.
	 */
	return 0;
}

static int ili7835_enable(struct drm_panel *panel)
{
	struct ili7835 *ctx = container_of(panel, struct ili7835, panel);

	mutex_lock(&ctx->lock);
	if (!ctx->enabled) {
		if (ctx->backlight) {
			ctx->backlight->props.power = FB_BLANK_UNBLANK;
			backlight_update_status(ctx->backlight);
		}
		ctx->enabled = true;
	}
	mutex_unlock(&ctx->lock);
	return 0;
}

static int ili7835_disable(struct drm_panel *panel)
{
	struct ili7835 *ctx = container_of(panel, struct ili7835, panel);

	mutex_lock(&ctx->lock);
	if (ctx->enabled || panel->enabled) {
		if (ctx->backlight) {
			ctx->backlight->props.power = FB_BLANK_POWERDOWN;
			backlight_update_status(ctx->backlight);
		}
		ctx->enabled = false;
	}
	mutex_unlock(&ctx->lock);
	return 0;
}

static int ili7835_modes(struct drm_panel *panel, struct drm_connector *connector)
{
	struct ili7835 *ctx = container_of(panel, struct ili7835, panel);
	struct drm_display_mode *m = drm_mode_duplicate(connector->dev, &ctx->mode);

	if (!m)
		return -ENOMEM;
	m->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	connector->display_info.width_mm = m->width_mm;
	connector->display_info.height_mm = m->height_mm;
	drm_mode_probed_add(connector, m);
	return 1;
}

static const struct drm_panel_funcs ili7835_funcs = {
	.prepare = ili7835_prepare,
	.unprepare = ili7835_unprepare,
	.enable = ili7835_enable,
	.disable = ili7835_disable,
	.get_modes = ili7835_modes,
};

static int ili7835_brightness(void *dsi, dcs_write_gce cb, void *handle,
			      unsigned int level)
{
	u8 cmd[3] = { 0x51 };

	if (!cb)
		return -EINVAL;
	level = min(level, 1023U);
	cmd[1] = level >> 8;
	cmd[2] = level;
	cb(dsi, handle, cmd, sizeof(cmd));
	return 0;
}

static int ili7835_ext_reset(struct drm_panel *panel, int on)
{
	struct ili7835 *ctx = container_of(panel, struct ili7835, panel);
	int level = !!on;

	mutex_lock(&ctx->lock);
	gpiod_direction_output(ctx->reset, level);
	gpiod_direction_output(ctx->bias, level);
	mutex_unlock(&ctx->lock);
	return 0;
}

static int ili7835_ata_check(struct drm_panel *panel)
{
	struct ili7835 *ctx = container_of(panel, struct ili7835, panel);
	u8 buf[3] = { 0 };
	ssize_t ret;

	ret = mipi_dsi_dcs_read(ctx->dsi, 0x0a, buf, sizeof(buf));
	if (ret < 0)
		return 0;
	return buf[0] == 0x9c;
}

static int ili7835_doze_enable_start(struct drm_panel *panel, void *dsi,
				     dcs_write_gce cb, void *handle)
{
	return 0;
}

static int ili7835_doze_enable(struct drm_panel *panel, void *dsi,
			       dcs_write_gce cb, void *handle)
{
	static const u8 p2[] = { 0xff, 0x78, 0x35, 0x02 };
	static const u8 c47[] = { 0x47, 0x3f };
	static const u8 p0[] = { 0xff, 0x78, 0x35, 0x00 };
	static const u8 c53[] = { 0x53, 0x2e };
	struct ili7835 *ctx = container_of(panel, struct ili7835, panel);
	ssize_t ret;

	mutex_lock(&ctx->lock);
	ret = mipi_dsi_generic_write(ctx->dsi, p2, sizeof(p2));
	if (ret >= 0)
		ret = mipi_dsi_dcs_write_buffer(ctx->dsi, c47, sizeof(c47));
	if (ret >= 0)
		ret = mipi_dsi_generic_write(ctx->dsi, p0, sizeof(p0));
	if (ret >= 0)
		ret = mipi_dsi_dcs_write_buffer(ctx->dsi, c53, sizeof(c53));
	ctx->doze_enter_ms = jiffies_to_msecs(jiffies);
	mutex_unlock(&ctx->lock);
	if (ret < 0)
		dev_warn(&ctx->dsi->dev, "doze enable DSI error %zd\n", ret);
	return 0;
}

static int ili7835_doze_disable(struct drm_panel *panel, void *dsi,
				dcs_write_gce cb, void *handle)
{
	static const u8 p2[] = { 0xff, 0x78, 0x35, 0x02 };
	static const u8 c47[] = { 0x47, 0x1f };
	static const u8 p0[] = { 0xff, 0x78, 0x35, 0x00 };
	static const u8 c53[] = { 0x53, 0x2c };
	struct ili7835 *ctx = container_of(panel, struct ili7835, panel);
	u32 elapsed;
	ssize_t ret;

	mutex_lock(&ctx->lock);
	elapsed = jiffies_to_msecs(jiffies) - ctx->doze_enter_ms;
	if (elapsed <= 66)
		msleep(67 - elapsed);
	ret = mipi_dsi_generic_write(ctx->dsi, p2, sizeof(p2));
	if (ret >= 0)
		ret = mipi_dsi_dcs_write_buffer(ctx->dsi, c47, sizeof(c47));
	if (ret >= 0)
		ret = mipi_dsi_generic_write(ctx->dsi, p0, sizeof(p0));
	if (ret >= 0)
		ret = mipi_dsi_dcs_write_buffer(ctx->dsi, c53, sizeof(c53));
	mutex_unlock(&ctx->lock);
	if (ret < 0)
		dev_warn(&ctx->dsi->dev, "doze disable DSI error %zd\n", ret);
	return 0;
}

static int ili7835_doze_post_disp_on(struct drm_panel *panel, void *dsi,
				     dcs_write_gce cb, void *handle)
{
	return 0;
}

static int ili7835_doze_area(struct drm_panel *panel, void *dsi,
			     dcs_write_gce cb, void *handle)
{
	return 0;
}

static unsigned long ili7835_doze_get_mode_flags(struct drm_panel *panel,
						 int aod_en)
{
	return MIPI_DSI_MODE_LPM | MIPI_DSI_CLOCK_NON_CONTINUOUS;
}

static struct mtk_panel_funcs ili7835_ext_funcs = {
	.set_backlight_cmdq = ili7835_brightness,
	.reset = ili7835_ext_reset,
	.ata_check = ili7835_ata_check,
	.doze_enable_start = ili7835_doze_enable_start,
	.doze_enable = ili7835_doze_enable,
	.doze_disable = ili7835_doze_disable,
	.doze_post_disp_on = ili7835_doze_post_disp_on,
	.doze_area = ili7835_doze_area,
	.doze_get_mode_flags = ili7835_doze_get_mode_flags,
};

static struct mtk_panel_params ili7835_params = {
	.pll_clk = 560,
	.data_rate = 1120,
	.cust_esd_check = 1,
	.esd_check_enable = 1,
	.lcm_esd_check_table[0] = {
		.cmd = 0x0a,
		.count = 1,
		.para_list[0] = 0x9c,
	},
	.lcm_color_mode = 9, /* MTK_DRM_COLOR_MODE_DISPLAY_P3 */
	.physical_width_um = 69556,
	.physical_height_um = 154568,
	.lp_perline_en = 1,
};

static void ili7835_remove_ext(struct drm_panel *panel)
{
	struct mtk_panel_ctx *ext = find_panel_ctx(panel);

	if (ext) {
		mtk_panel_detach(ext);
		mtk_panel_remove(ext);
	}
}

static int ili7835_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct device_node *np = dev->of_node;
	struct ili7835 *ctx;
	u32 lanes;
	int ret;

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	drm_panel_init(&ctx->panel, dev, &ili7835_funcs, DRM_MODE_CONNECTOR_DSI);
	ctx->dsi = dsi;
	mutex_init(&ctx->lock);
	ctx->on = of_get_property(np, "infinix,on-sequence", &ctx->on_len);
	ctx->off = of_get_property(np, "infinix,off-sequence", &ctx->off_len);
	if (ili7835_sequence(ctx, ctx->on, ctx->on_len, false, false) ||
	    ili7835_sequence(ctx, ctx->off, ctx->off_len, false, false) ||
	    of_property_read_u32(np, "dsi-lanes", &lanes) || !lanes || lanes > 4)
		return dev_err_probe(dev, -EINVAL, "missing or invalid panel data\n");
	ret = of_get_drm_panel_display_mode(np, &ctx->mode, NULL);
	if (ret)
		return ret;
	if (ctx->mode.hdisplay != 1080 || ctx->mode.vdisplay != 2400 ||
	    drm_mode_vrefresh(&ctx->mode) != 60)
		return -EINVAL;
	ctx->backlight = devm_of_find_backlight(dev);
	if (IS_ERR(ctx->backlight))
		return PTR_ERR(ctx->backlight);
	ctx->reset = devm_gpiod_get(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(ctx->reset))
		return PTR_ERR(ctx->reset);
	ctx->bias = devm_gpiod_get(dev, "bias", GPIOD_ASIS);
	if (IS_ERR(ctx->bias))
		return PTR_ERR(ctx->bias);
	dsi->lanes = lanes;
	dsi->format = MIPI_DSI_FMT_RGB888;
	/* Stock bit 9 enabled EOT. In 6.12 EOT is enabled by default. */
	dsi->mode_flags = MIPI_DSI_MODE_LPM | MIPI_DSI_CLOCK_NON_CONTINUOUS;
	mipi_dsi_set_drvdata(dsi, ctx);
	ret = mtk_panel_ext_create(dev, &ili7835_params, &ili7835_ext_funcs,
				   &ctx->panel);
	if (ret)
		return ret;
	drm_panel_add(&ctx->panel);
	ret = mipi_dsi_attach(dsi);
	if (ret) {
		drm_panel_remove(&ctx->panel);
		ili7835_remove_ext(&ctx->panel);
	}
	return ret;
}

static void ili7835_remove(struct mipi_dsi_device *dsi)
{
	struct ili7835 *ctx = mipi_dsi_get_drvdata(dsi);

	drm_panel_disable(&ctx->panel);
	drm_panel_unprepare(&ctx->panel);
	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);
	ili7835_remove_ext(&ctx->panel);
}

static const struct of_device_id ili7835_match[] = {
	{ .compatible = "ili7835,fhdp,dsi,cmd,edo,edo,x676b" },
	{}
};
MODULE_DEVICE_TABLE(of, ili7835_match);

static struct mipi_dsi_driver ili7835_driver = {
	.probe = ili7835_probe,
	.remove = ili7835_remove,
	.driver = {
		.name = "panel-ili7835-x676c",
		.of_match_table = ili7835_match,
	},
};
module_mipi_dsi_driver(ili7835_driver);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Infinix X676C ILI7835 EDO command-mode panel");
