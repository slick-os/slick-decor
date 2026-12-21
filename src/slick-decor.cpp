#define WLR_USE_UNSTABLE

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <string>

#include <wayfire/core.hpp>
#include <wayfire/debug.hpp>
#include <wayfire/output.hpp>
#include <wayfire/plugin.hpp>
#include <wayfire/plugins/common/cairo-util.hpp>
#include <wayfire/render.hpp>
#include <wayfire/scene-input.hpp>
#include <wayfire/scene-operations.hpp>
#include <wayfire/scene-render.hpp>
#include <wayfire/scene.hpp>
#include <wayfire/seat.hpp>
#include <wayfire/signal-definitions.hpp>
#include <wayfire/toplevel-view.hpp>
#include <wayfire/toplevel.hpp>
#include <wayfire/txn/transaction-manager.hpp>
#include <wayfire/view.hpp>
#include <wayfire/window-manager.hpp>

#include <cairo.h>
#include <linux/input-event-codes.h>
#include <pango/pangocairo.h>

namespace
{
constexpr int RESIZE_PAD = 6;
constexpr int TITLEBAR_H = 34;
constexpr int MARGIN_LEFT = RESIZE_PAD;
constexpr int MARGIN_RIGHT = RESIZE_PAD;
constexpr int MARGIN_BOTTOM = RESIZE_PAD;
constexpr int MARGIN_TOP = RESIZE_PAD + TITLEBAR_H;

constexpr int BTN_SIZE = 22;
constexpr int BTN_GAP = 4;
constexpr int BTN_RIGHT_PAD = 10;

static bool is_light_theme()
{
    const char *xdg = std::getenv("XDG_CONFIG_HOME");
    const char *home = std::getenv("HOME");
    std::string path = xdg ? std::string(xdg) : (std::string(home ? home : "/home/slick") + "/.config");
    path += "/slickos/theme";
    std::ifstream f(path);
    std::string val;
    if (f >> val)
    {
        return val == "light";
    }
    return false;
}

static void draw_top_rounded_rect(cairo_t *cr, double x, double y, double w, double h, double rt, double rb)
{
    double r_top = std::min(rt, std::min(w, h) * 0.5);
    double r_bot = std::min(rb, std::min(w, h) * 0.5);
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r_top, y + r_top, r_top, -M_PI / 2.0, 0.0);
    cairo_arc(cr, x + w - r_bot, y + h - r_bot, r_bot, 0.0, M_PI / 2.0);
    cairo_arc(cr, x + r_bot, y + h - r_bot, r_bot, M_PI / 2.0, M_PI);
    cairo_arc(cr, x + r_top, y + r_top, r_top, M_PI, 3.0 * M_PI / 2.0);
    cairo_close_path(cr);
}

static void draw_rounded_rect(cairo_t *cr, double x, double y, double w, double h, double r)
{
    draw_top_rounded_rect(cr, x, y, w, h, r, r);
}

class slick_decoration_node_t : public wf::scene::node_t, public wf::pointer_interaction_t
{
    class render_instance_t : public wf::scene::simple_render_instance_t<slick_decoration_node_t>
    {
      public:
        using simple_render_instance_t::simple_render_instance_t;

        void render(const wf::scene::render_instruction_t& data) override
        {
            self->ensure_texture();
            if (!self->texture.get_texture())
            {
                return;
            }
            auto g = self->get_bounding_box();
            data.pass->add_texture(self->texture.get_texture(), data.target, g, data.damage);
        }
    };

    wayfire_toplevel_view view;
    wf::owned_texture_t texture;
    int cached_w = 0;
    int cached_h = 0;
    bool cached_active = false;
    bool cached_max = false;
    bool cached_light = true;
    std::string cached_title;
    int hover_btn = -1; // 0=min, 1=max, 2=close
    bool dirty = true;
    uint32_t last_title_click_ms = 0;

    bool is_maximized() const
    {
        return view->toplevel()->current().tiled_edges == wf::TILED_EDGES_ALL;
    }

    int cur_pad() const
    {
        return is_maximized() ? 0 : RESIZE_PAD;
    }

    std::string resolve_title() const
    {
        std::string title = view->get_title();
        if (title.empty())
        {
            title = view->get_app_id();
        }
        if (title.empty())
        {
            title = "Window";
        }
        if (title.size() > 42)
        {
            title = title.substr(0, 39) + "...";
        }
        return title;
    }

    int hit_test_button(wf::pointf_t local, int total_w) const
    {
        int pad = cur_pad();
        double by = pad + (TITLEBAR_H - BTN_SIZE) * 0.5;
        if (local.y < by - 2 || local.y > by + BTN_SIZE + 2)
        {
            return -1;
        }
        // Buttons from right to left: 2=close, 1=max, 0=min
        for (int i = 0; i < 3; ++i)
        {
            int idx = 2 - i;
            double bx = total_w - pad - BTN_RIGHT_PAD - (i + 1) * BTN_SIZE - i * BTN_GAP;
            if (local.x >= bx - 2 && local.x <= bx + BTN_SIZE + 2)
            {
                return idx;
            }
        }
        return -1;
    }

    uint32_t hit_test_resize_edges(wf::pointf_t local, int w, int h) const
    {
        if (is_maximized())
        {
            return 0;
        }
        constexpr double CORNER = 16.0;
        constexpr double EDGE = RESIZE_PAD + 2.0;

        uint32_t edges = 0;
        bool near_left = local.x <= EDGE;
        bool near_right = local.x >= w - EDGE;
        bool near_top = local.y <= RESIZE_PAD;
        bool near_bottom = local.y >= h - EDGE;

        if (near_left)
            edges |= WLR_EDGE_LEFT;
        if (near_right)
            edges |= WLR_EDGE_RIGHT;
        if (near_top)
            edges |= WLR_EDGE_TOP;
        if (near_bottom)
            edges |= WLR_EDGE_BOTTOM;

        // Expand corner grab zones along edges
        if (edges != 0)
        {
            if ((near_left || near_right) && local.y <= CORNER)
                edges |= WLR_EDGE_TOP;
            if ((near_left || near_right) && local.y >= h - CORNER)
                edges |= WLR_EDGE_BOTTOM;
            if ((near_top || near_bottom) && local.x <= CORNER)
                edges |= WLR_EDGE_LEFT;
            if ((near_top || near_bottom) && local.x >= w - CORNER)
                edges |= WLR_EDGE_RIGHT;
        }
        return edges;
    }

    std::string cursor_name_for_edges(uint32_t edges) const
    {
        if (edges == (WLR_EDGE_TOP | WLR_EDGE_LEFT))
            return "top_left_corner";
        if (edges == (WLR_EDGE_TOP | WLR_EDGE_RIGHT))
            return "top_right_corner";
        if (edges == (WLR_EDGE_BOTTOM | WLR_EDGE_LEFT))
            return "bottom_left_corner";
        if (edges == (WLR_EDGE_BOTTOM | WLR_EDGE_RIGHT))
            return "bottom_right_corner";
        if (edges & WLR_EDGE_LEFT)
            return "left_side";
        if (edges & WLR_EDGE_RIGHT)
            return "right_side";
        if (edges & WLR_EDGE_TOP)
            return "top_side";
        if (edges & WLR_EDGE_BOTTOM)
            return "bottom_side";
        return "default";
    }

    void ensure_texture()
    {
        auto box = get_bounding_box();
        if (box.width <= 0 || box.height <= 0)
        {
            return;
        }

        bool active = view->activated;
        bool maximized = is_maximized();
        bool light = is_light_theme();
        std::string title = resolve_title();
        if (!dirty && box.width == cached_w && box.height == cached_h &&
            active == cached_active && maximized == cached_max &&
            light == cached_light && title == cached_title)
        {
            return;
        }

        cached_w = box.width;
        cached_h = box.height;
        cached_active = active;
        cached_max = maximized;
        cached_light = light;
        cached_title = title;
        dirty = false;

        cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, cached_w, cached_h);
        cairo_t *cr = cairo_create(surf);

        cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
        cairo_paint(cr);
        cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

        int pad = maximized ? 0 : RESIZE_PAD;
        double r_top = maximized ? 0.0 : 12.0;
        double r_bot = 0.0;

        // Visual window bounds inside invisible RESIZE_PAD
        double wx = pad - 0.5;
        double wy = pad - 0.5;
        double ww = cached_w - 2.0 * pad + 1.0;
        double wh = cached_h - 2.0 * pad + 1.0;
        if (maximized)
        {
            wx = 0.0;
            wy = 0.0;
            ww = cached_w;
            wh = cached_h;
        }

        // Top title bar clipped to top-rounded window
        cairo_save(cr);
        draw_top_rounded_rect(cr, wx, wy, ww, wh, r_top, r_bot);
        cairo_clip(cr);

        cairo_rectangle(cr, wx, wy, ww, TITLEBAR_H + 1.0);
        if (light)
        {
            if (active)
                cairo_set_source_rgba(cr, 0.97, 0.97, 0.98, 0.96);
            else
                cairo_set_source_rgba(cr, 0.92, 0.93, 0.95, 0.93);
        }
        else
        {
            if (active)
                cairo_set_source_rgba(cr, 0.06, 0.08, 0.13, 0.96);
            else
                cairo_set_source_rgba(cr, 0.05, 0.06, 0.09, 0.92);
        }
        cairo_fill(cr);

        cairo_move_to(cr, wx, pad + TITLEBAR_H - 0.5);
        cairo_line_to(cr, wx + ww, pad + TITLEBAR_H - 0.5);
        if (light)
            cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, active ? 0.09 : 0.05);
        else
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, active ? 0.09 : 0.04);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);
        cairo_restore(cr);

        if (!maximized)
        {
            // Subtle outer border
            draw_top_rounded_rect(cr, wx, wy, ww, wh, r_top, r_bot);
            if (light)
                cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, active ? 0.14 : 0.08);
            else
                cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, active ? 0.14 : 0.07);
            cairo_set_line_width(cr, 1.0);
            cairo_stroke(cr);
        }

        PangoLayout *layout = pango_cairo_create_layout(cr);
        PangoFontDescription *desc = pango_font_description_from_string("DejaVu Sans Bold 9.5");
        pango_layout_set_font_description(layout, desc);
        pango_layout_set_text(layout, cached_title.c_str(), -1);

        int tw = 0, th = 0;
        pango_layout_get_pixel_size(layout, &tw, &th);
        if (light)
            cairo_set_source_rgba(cr, 0.08, 0.10, 0.14, active ? 0.92 : 0.45);
        else
            cairo_set_source_rgba(cr, 0.92, 0.95, 0.98, active ? 0.94 : 0.50);
        cairo_move_to(cr, (cached_w - tw) * 0.5, pad + (TITLEBAR_H - th) * 0.5);
        pango_cairo_show_layout(cr, layout);

        pango_font_description_free(desc);
        g_object_unref(layout);

        double by = pad + (TITLEBAR_H - BTN_SIZE) * 0.5;
        double pill_x = cached_w - pad - BTN_RIGHT_PAD - 3 * BTN_SIZE - 2 * BTN_GAP - 4.0;
        double pill_w = 3 * BTN_SIZE + 2 * BTN_GAP + 8.0;
        draw_rounded_rect(cr, pill_x, by - 2.0, pill_w, BTN_SIZE + 4.0, (BTN_SIZE + 4.0) * 0.5);
        if (light)
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, active ? 0.95 : 0.70);
        else
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, active ? 0.09 : 0.05);
        cairo_fill_preserve(cr);
        if (light)
            cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.08);
        else
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.10);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);

        for (int i = 0; i < 3; ++i)
        {
            int idx = 2 - i; // 2=close, 1=max, 0=min
            double bx = cached_w - pad - BTN_RIGHT_PAD - (i + 1) * BTN_SIZE - i * BTN_GAP;
            double cx = bx + BTN_SIZE * 0.5;
            double cy = by + BTN_SIZE * 0.5;

            if (hover_btn == idx)
            {
                draw_rounded_rect(cr, bx, by, BTN_SIZE, BTN_SIZE, BTN_SIZE * 0.5);
                if (idx == 2)
                {
                    cairo_set_source_rgba(cr, 0.94, 0.27, 0.27, 0.90);
                }
                else if (light)
                {
                    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.08);
                }
                else
                {
                    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.16);
                }
                cairo_fill(cr);
            }

            if (light && !(hover_btn == idx && idx == 2))
                cairo_set_source_rgba(cr, 0.08, 0.10, 0.14, active ? 0.90 : 0.45);
            else
                cairo_set_source_rgba(cr, 0.95, 0.97, 1.0, active ? 0.92 : 0.45);
            cairo_set_line_width(cr, 1.5);
            cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);

            if (idx == 0)
            {
                cairo_move_to(cr, cx - 4.2, cy);
                cairo_line_to(cr, cx + 4.2, cy);
                cairo_stroke(cr);
            }
            else if (idx == 1)
            {
                draw_rounded_rect(cr, cx - 4.0, cy - 4.0, 8.0, 8.0, 2.0);
                cairo_fill(cr);
            }
            else
            {
                cairo_move_to(cr, cx - 3.8, cy - 3.8);
                cairo_line_to(cr, cx + 3.8, cy + 3.8);
                cairo_move_to(cr, cx + 3.8, cy - 3.8);
                cairo_line_to(cr, cx - 3.8, cy + 3.8);
                cairo_stroke(cr);
            }
        }

        cairo_surface_flush(surf);
        texture = wf::owned_texture_t(surf);
        cairo_destroy(cr);
        cairo_surface_destroy(surf);
    }

    wf::pointf_t local_from_cursor() const
    {
        auto vg = view->get_geometry();
        wf::pointf_t og_pos{0.0, 0.0};
        if (auto out = view->get_output())
        {
            auto og = out->get_layout_geometry();
            og_pos.x = og.x;
            og_pos.y = og.y;
        }
        auto cursor = wf::get_core().get_cursor_position();
        return {cursor.x - (vg.x + og_pos.x), cursor.y - (vg.y + og_pos.y)};
    }

    void update_hover_and_cursor()
    {
        auto vg = view->get_geometry();
        wf::pointf_t local = local_from_cursor();
        int next_hover = hit_test_button(local, vg.width);
        if (next_hover != hover_btn)
        {
            hover_btn = next_hover;
            mark_dirty();
        }
        uint32_t edges = (next_hover >= 0) ? 0 : hit_test_resize_edges(local, vg.width, vg.height);
        wf::get_core().set_cursor(cursor_name_for_edges(edges));
    }

  public:
    explicit slick_decoration_node_t(wayfire_toplevel_view v)
        : node_t(false), view(v)
    {}

    void mark_dirty()
    {
        dirty = true;
        wf::scene::damage_node(this->shared_from_this(), get_bounding_box());
    }

    void gen_render_instances(std::vector<wf::scene::render_instance_uptr>& instances,
        wf::scene::damage_callback push_damage, wf::output_t *output) override
    {
        instances.push_back(std::make_unique<render_instance_t>(this, push_damage, output));
    }

    wf::geometry_t get_bounding_box() override
    {
        auto g = view->get_geometry();
        int pad = cur_pad();
        wf::geometry_t box{};
        box.x = -pad;
        box.y = -(pad + TITLEBAR_H);
        box.width = g.width;
        box.height = g.height;
        return box;
    }

    wf::pointer_interaction_t& pointer_interaction() override
    {
        return *this;
    }

    std::optional<wf::scene::input_node_t> find_node_at(const wf::pointf_t& at) override
    {
        auto box = get_bounding_box();
        if (at.x < box.x || at.x >= box.x + box.width ||
            at.y < box.y || at.y >= box.y + box.height)
        {
            return std::nullopt;
        }

        int pad = cur_pad();
        wf::pointf_t local{at.x - box.x, at.y - box.y};
        if (local.x < pad || local.x >= box.width - pad ||
            local.y < (pad + TITLEBAR_H) || local.y >= box.height - pad)
        {
            return wf::scene::input_node_t{this, local};
        }
        return std::nullopt;
    }

    void handle_pointer_enter(wf::pointf_t) override
    {
        update_hover_and_cursor();
    }

    void handle_pointer_motion(wf::pointf_t, uint32_t) override
    {
        update_hover_and_cursor();
    }

    void handle_pointer_leave() override
    {
        if (hover_btn != -1)
        {
            hover_btn = -1;
            mark_dirty();
        }
        wf::get_core().set_cursor("default");
    }

    void handle_pointer_button(const wlr_pointer_button_event& event) override
    {
        if (event.button != BTN_LEFT || event.state != WL_POINTER_BUTTON_STATE_PRESSED)
        {
            return;
        }

        auto vg = view->get_geometry();
        wf::pointf_t local = local_from_cursor();

        int btn = hit_test_button(local, vg.width);
        if (btn == 0)
        {
            wf::get_core().default_wm->minimize_request(view, true);
            return;
        }
        if (btn == 1)
        {
            if (view->toplevel()->current().tiled_edges == wf::TILED_EDGES_ALL)
            {
                wf::get_core().default_wm->tile_request(view, 0);
            }
            else
            {
                wf::get_core().default_wm->tile_request(view, wf::TILED_EDGES_ALL);
            }
            return;
        }
        if (btn == 2)
        {
            view->close();
            return;
        }

        uint32_t edges = hit_test_resize_edges(local, vg.width, vg.height);
        if (edges != 0)
        {
            wf::get_core().default_wm->resize_request(view, edges);
        }
        else if (local.y < cur_pad() + TITLEBAR_H)
        {
            if (event.time_msec - last_title_click_ms < 350)
            {
                last_title_click_ms = 0;
                if (view->toplevel()->current().tiled_edges == wf::TILED_EDGES_ALL)
                {
                    wf::get_core().default_wm->tile_request(view, 0);
                }
                else
                {
                    wf::get_core().default_wm->tile_request(view, wf::TILED_EDGES_ALL);
                }
            }
            else
            {
                last_title_click_ms = event.time_msec;
                wf::get_core().default_wm->move_request(view);
            }
        }
    }
};

class slick_decor_plugin_t : public wf::plugin_interface_t
{
    std::map<wf::toplevel_view_interface_t*, std::shared_ptr<slick_decoration_node_t>> nodes;
    wl_event_source *theme_timer = nullptr;
    bool last_light = true;

    static int on_theme_timer(void *data)
    {
        auto *self = static_cast<slick_decor_plugin_t*>(data);
        bool now_light = is_light_theme();
        if (now_light != self->last_light)
        {
            self->last_light = now_light;
            for (auto& [_, node] : self->nodes)
            {
                node->mark_dirty();
            }
        }
        if (self->theme_timer)
        {
            wl_event_source_timer_update(self->theme_timer, 300);
        }
        return 0;
    }

    wf::decoration_margins_t margins_for(wf::toplevel_view_interface_t *v)
    {
        if (v->toplevel()->pending().fullscreen)
        {
            return {0, 0, 0, 0};
        }
        if (v->toplevel()->pending().tiled_edges == wf::TILED_EDGES_ALL)
        {
            return {0, 0, 0, TITLEBAR_H};
        }
        return {MARGIN_LEFT, MARGIN_RIGHT, MARGIN_BOTTOM, MARGIN_TOP};
    }

    void attach_view(wayfire_toplevel_view view)
    {
        if (!view || nodes.count(view.get()))
        {
            return;
        }
        if (!view->should_be_decorated())
        {
            return;
        }
        auto node = std::make_shared<slick_decoration_node_t>(view);
        nodes[view.get()] = node;
        wf::scene::add_front(view->get_surface_root_node(), node);
        view->toplevel()->pending().margins = margins_for(view.get());
        wf::get_core().tx_manager->schedule_object(view->toplevel());
    }

    void detach_view(wf::toplevel_view_interface_t *v)
    {
        auto it = nodes.find(v);
        if (it != nodes.end())
        {
            wf::scene::remove_child(it->second);
            nodes.erase(it);
        }
    }

    wf::signal::connection_t<wf::view_mapped_signal> on_mapped =
        [this](wf::view_mapped_signal *ev)
    {
        if (auto tv = wf::toplevel_cast(ev->view))
        {
            attach_view(tv);
        }
    };

    wf::signal::connection_t<wf::view_unmapped_signal> on_unmapped =
        [this](wf::view_unmapped_signal *ev)
    {
        if (auto tv = wf::toplevel_cast(ev->view))
        {
            detach_view(tv.get());
        }
    };

    wf::signal::connection_t<wf::view_activated_state_signal> on_activated =
        [this](wf::view_activated_state_signal *ev)
    {
        if (auto tv = wf::toplevel_cast(ev->view))
        {
            auto it = nodes.find(tv.get());
            if (it != nodes.end())
            {
                it->second->mark_dirty();
            }
        }
    };

    wf::signal::connection_t<wf::view_title_changed_signal> on_title =
        [this](wf::view_title_changed_signal *ev)
    {
        if (auto tv = wf::toplevel_cast(ev->view))
        {
            auto it = nodes.find(tv.get());
            if (it != nodes.end())
            {
                it->second->mark_dirty();
            }
        }
    };

    wf::signal::connection_t<wf::view_tiled_signal> on_tiled =
        [this](wf::view_tiled_signal *ev)
    {
        if (!ev->view)
        {
            return;
        }
        auto it = nodes.find(ev->view.get());
        if (it != nodes.end())
        {
            ev->view->toplevel()->pending().margins = margins_for(ev->view.get());
            ev->view->set_geometry(ev->view->get_geometry());
            it->second->mark_dirty();
        }
    };

    wf::signal::connection_t<wf::txn::new_transaction_signal> on_new_tx =
        [this](wf::txn::new_transaction_signal *ev)
    {
        for (const auto& obj : ev->tx->get_objects())
        {
            if (auto tl = std::dynamic_pointer_cast<wf::toplevel_t>(obj))
            {
                for (const auto& [v, _] : nodes)
                {
                    if (v->toplevel() == tl)
                    {
                        tl->pending().margins = margins_for(v);
                        break;
                    }
                }
            }
        }
    };

  public:
    void init() override
    {
        auto& core = wf::get_core();
        last_light = is_light_theme();
        theme_timer = wl_event_loop_add_timer(core.ev_loop, on_theme_timer, this);
        if (theme_timer)
        {
            wl_event_source_timer_update(theme_timer, 300);
        }
        core.connect(&on_mapped);
        core.connect(&on_unmapped);
        core.connect(&on_activated);
        core.connect(&on_title);
        core.connect(&on_tiled);
        core.tx_manager->connect(&on_new_tx);

        for (auto& v : core.get_all_views())
        {
            if (auto tv = wf::toplevel_cast(v))
            {
                if (tv->is_mapped())
                {
                    attach_view(tv);
                }
            }
        }
    }

    void fini() override
    {
        if (theme_timer)
        {
            wl_event_source_remove(theme_timer);
            theme_timer = nullptr;
        }
        for (auto& [_, node] : nodes)
        {
            wf::scene::remove_child(node);
        }
        nodes.clear();
    }
};
} // namespace

DECLARE_WAYFIRE_PLUGIN(slick_decor_plugin_t);
