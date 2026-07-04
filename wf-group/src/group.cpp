/*
 * wf-tab-group: Compiz-style window tabbing for Wayfire.
 *
 * Grouping a window "tabs" every window it overlaps: they shrink into a
 * horizontal tab bar of live thumbnails along the top edge of the visible
 * window, like the original Compiz group plugin. Clicking a thumbnail
 * switches tabs with a smooth animation. The tab bar follows the window
 * 1:1 while it is dragged, and the hidden windows travel with the group.
 *
 * Stacking is handled the same way wayfire's own wm-actions plugin
 * implements always-on-top: thumbnails are reparented into a dedicated
 * scene node in front of the workspace layer, so they can never fall
 * behind other windows, no matter what gets raised.
 */

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <vector>

#include <wayfire/core.hpp>
#include <wayfire/output.hpp>
#include <wayfire/per-output-plugin.hpp>
#include <wayfire/plugin.hpp>
#include <wayfire/render-manager.hpp>
#include <wayfire/scene-operations.hpp>
#include <wayfire/scene.hpp>
#include <wayfire/seat.hpp>
#include <wayfire/signal-definitions.hpp>
#include <wayfire/toplevel-view.hpp>
#include <wayfire/util/duration.hpp>
#include <wayfire/view-helpers.hpp>
#include <wayfire/view-transform.hpp>
#include <wayfire/view.hpp>
#include <wayfire/workarea.hpp>
#include <wayfire/workspace-set.hpp>

static bool boxes_intersect(const wf::geometry_t& a, const wf::geometry_t& b)
{
    return !(b.x >= a.x + a.width || a.x >= b.x + b.width ||
        b.y >= a.y + a.height || a.y >= b.y + b.height);
}

static bool point_inside(const wf::geometry_t& g, int x, int y)
{
    return (x >= g.x) && (x < g.x + g.width) && (y >= g.y) && (y < g.y + g.height);
}

/**
 * Scene node placed in front of the workspace layer. Thumbnail views are
 * reparented into this node while tabbed, which keeps them above all
 * regular windows without ever having to fight the stacking order.
 * (This is the exact mechanism wm-actions uses for always-on-top.)
 */
class tab_overlay_node_t : public wf::scene::output_node_t
{
  public:
    using output_node_t::output_node_t;

    std::string stringify() const override
    {
        return "tab-group overlay " + stringify_flags();
    }
};

/** One window in a group. */
struct tab_t
{
    wayfire_toplevel_view view;
    /** Set while this window is shown as a thumbnail. */
    std::shared_ptr<wf::scene::view_2d_transformer_t> transformer;
    /** True for the one full-size, visible window of the group. */
    bool active = false;
    /** Current on-screen rectangle of the thumbnail. */
    wf::geometry_t tab_geometry = {0, 0, 0, 0};
};

struct tab_group_t
{
    std::vector<tab_t> tabs;
    /** Last seen visual bounding box of the active view; used by the
     * per-frame follow hook to detect movement. */
    wf::geometry_t last_anchor_box = {0, 0, 0, 0};
};

class wayfire_tab_group : public wf::per_output_plugin_instance_t
{
  private:
    wf::option_wrapper_t<int> tab_height{"group/tab_height"};
    wf::option_wrapper_t<int> tab_spacing{"group/tab_spacing"};
    wf::option_wrapper_t<int> tab_margin{"group/tab_margin"};
    wf::option_wrapper_t<wf::keybinding_t> toggle_key{"group/toggle"};
    wf::option_wrapper_t<wf::buttonbinding_t> click_binding{"group/click"};
    wf::option_wrapper_t<wf::animation_description_t> animation_duration{"group/duration"};

    std::map<wayfire_view, std::shared_ptr<tab_group_t>> view_to_group;
    wf::scene::floating_inner_ptr overlay_node;
    const std::string transformer_name = "tab-group";

    /** Guard so that moving tabbed views ourselves doesn't re-trigger the
     * geometry-changed handler. */
    bool self_move = false;

    /* ----------------------- animation state -------------------------- */

    enum class op_t
    {
        NONE,
        TAB,    /* group creation: windows shrink into the tab bar     */
        UNTAB,  /* group dissolution: windows grow back to full size   */
        SWITCH, /* tab switch: one grows, the rest re-flow in the bar  */
    };

    struct anim_t
    {
        wayfire_toplevel_view view;
        std::shared_ptr<wf::scene::view_2d_transformer_t> transformer;
        double sx0, sy0, tx0, ty0; /* start scale / translation  */
        double sx1, sy1, tx1, ty1; /* target scale / translation */
        bool ends_as_tab;
        wf::geometry_t final_tab_geometry = {0, 0, 0, 0};
    };

    std::vector<anim_t> anims;
    op_t current_op = op_t::NONE;
    std::shared_ptr<tab_group_t> anim_group;
    wf::animation::simple_animation_t progression{animation_duration};
    bool hook_set = false;

    /* --------------------------- helpers ------------------------------ */

    tab_t *get_active(const std::shared_ptr<tab_group_t>& group)
    {
        if (!group)
        {
            return nullptr;
        }

        for (auto& tab : group->tabs)
        {
            if (tab.active)
            {
                return &tab;
            }
        }

        return nullptr;
    }

    void pin_above(wayfire_toplevel_view view)
    {
        wf::scene::readd_front(overlay_node, view->get_root_node());
    }

    void unpin(wayfire_toplevel_view view)
    {
        wf::scene::readd_front(output->wset()->get_node(), view->get_root_node());
    }

    /**
     * Compute the target rectangle for every thumbnail, in tab order,
     * given the geometry of the visible window. The bar is a centered
     * horizontal row just above the window's top edge; if there is no
     * room above (e.g. maximized), it overlaps the title bar area
     * instead, like the Compiz tab bar did.
     */
    std::vector<wf::geometry_t> compute_tab_layout(
        const std::shared_ptr<tab_group_t>& group, const wf::geometry_t& anchor)
    {
        std::vector<wf::geometry_t> rects;

        std::vector<double> widths;
        double th = std::max(20, (int)tab_height);
        double total = 0.0;

        for (auto& tab : group->tabs)
        {
            if (tab.active)
            {
                continue;
            }

            auto g = tab.view->get_geometry();
            double w = (g.height > 0) ? ((double)g.width * th / g.height) : th;
            w = std::clamp(w, th / 2.0, th * 3.0);
            widths.push_back(w);
            total += w;
        }

        if (widths.empty())
        {
            return rects;
        }

        total += (double)tab_spacing * (widths.size() - 1);

        /* Shrink the whole bar uniformly if it is wider than the window. */
        double fit = 1.0;
        double avail = std::max(th, (double)anchor.width - 2.0 * (int)tab_margin);
        if (total > avail)
        {
            fit = avail / total;
        }

        double h = th * fit;
        double x = anchor.x + (anchor.width - total * fit) / 2.0;
        double y = anchor.y - h - (int)tab_margin;

        auto workarea = output->workarea->get_workarea();
        if (y < workarea.y)
        {
            y = anchor.y + (int)tab_margin;
        }

        for (double w : widths)
        {
            wf::geometry_t r;
            r.x = (int)std::round(x);
            r.y = (int)std::round(y);
            r.width  = std::max(1, (int)std::round(w * fit));
            r.height = std::max(1, (int)std::round(h));
            rects.push_back(r);
            x += (w + (double)tab_spacing) * fit;
        }

        return rects;
    }

    /**
     * Scale + translation which place @view exactly inside @rect.
     * The 2D transformer scales around the center of the view's current
     * geometry, hence the correction terms.
     */
    static void transform_for_rect(wayfire_toplevel_view view,
        const wf::geometry_t& rect,
        double& sx, double& sy, double& tx, double& ty)
    {
        auto g = view->get_geometry();
        sx = (g.width > 0) ? ((double)rect.width / g.width) : 1.0;
        sy = (g.height > 0) ? ((double)rect.height / g.height) : 1.0;

        double x_after_scale = g.x + g.width * (1.0 - sx) / 2.0;
        double y_after_scale = g.y + g.height * (1.0 - sy) / 2.0;

        tx = rect.x - x_after_scale;
        ty = rect.y - y_after_scale;
    }

    /**
     * Instantly place every thumbnail at its computed slot, damaging the
     * old and new regions so the change is repainted this very frame.
     *
     * The bar is anchored to the *visual* bounding box of the active view
     * rather than its committed geometry. This is crucial: during an
     * interactive move, wayfire's move plugin does not change the view's
     * geometry at all — it renders the view at an offset through a
     * "move-drag" transformer and only commits the geometry on release.
     * The visual bounding box includes that offset, so anchoring to it
     * makes the bar track the window through drags (and wobbly, snapping
     * previews, etc.) frame by frame.
     */
    void apply_tab_layout(const std::shared_ptr<tab_group_t>& group)
    {
        auto active = get_active(group);
        if (!active || !active->view)
        {
            return;
        }

        auto anchor_box = active->view->get_transformed_node()->get_bounding_box();
        group->last_anchor_box = anchor_box;

        auto rects = compute_tab_layout(group, anchor_box);

        size_t i = 0;
        for (auto& tab : group->tabs)
        {
            if (tab.active)
            {
                continue;
            }

            if (i >= rects.size())
            {
                break;
            }

            const auto& rect = rects[i++];
            if (!tab.transformer)
            {
                continue;
            }

            tab.view->damage();

            double sx, sy, tx, ty;
            transform_for_rect(tab.view, rect, sx, sy, tx, ty);
            tab.transformer->scale_x = sx;
            tab.transformer->scale_y = sy;
            tab.transformer->translation_x = tx;
            tab.transformer->translation_y = ty;
            tab.tab_geometry = rect;

            tab.view->damage();
        }
    }

    /* -------------------------- animations ---------------------------- */

    /**
     * Per-frame follower. Active whenever at least one group exists.
     * Checks the visual bounding box of each group's active view and
     * re-fits the tab bar the moment it changes, so the thumbnails move
     * in the same frame as the window — including during interactive
     * moves, where no geometry signals fire at all. When nothing moved,
     * this is just one bounding-box comparison per group per frame.
     */
    wf::effect_hook_t follow_hook = [=] ()
    {
        if (current_op != op_t::NONE)
        {
            /* Our own animation owns the transformers right now. */
            return;
        }

        for (auto& [view, group] : view_to_group)
        {
            auto active = get_active(group);
            if (!active || !active->view || (active->view != view))
            {
                /* Visit each group exactly once: through the map entry
                 * keyed by its own active view. */
                continue;
            }

            auto box = active->view->get_transformed_node()->get_bounding_box();
            if (box != group->last_anchor_box)
            {
                apply_tab_layout(group);
            }
        }
    };

    bool follow_hook_set = false;

    void update_follow_hook()
    {
        bool need = !view_to_group.empty();
        if (need && !follow_hook_set)
        {
            output->render->add_effect(&follow_hook, wf::OUTPUT_EFFECT_PRE);
            follow_hook_set = true;
        } else if (!need && follow_hook_set)
        {
            output->render->rem_effect(&follow_hook);
            follow_hook_set = false;
        }
    }

    void damage_anim_views()
    {
        for (auto& anim : anims)
        {
            if (anim.view)
            {
                anim.view->damage();
            }
        }
    }

    void start_animation(op_t op, const std::shared_ptr<tab_group_t>& group)
    {
        current_op = op;
        anim_group = group;
        if (!hook_set)
        {
            output->render->add_effect(&frame_hook, wf::OUTPUT_EFFECT_PRE);
            hook_set = true;
        }

        progression.animate(0, 1);
        damage_anim_views();
    }

    wf::effect_hook_t frame_hook = [=] ()
    {
        damage_anim_views();

        double p = progression.progress();
        p = p * p * (3.0 - 2.0 * p); /* smoothstep easing */

        for (auto& anim : anims)
        {
            if (!anim.transformer)
            {
                continue;
            }

            anim.transformer->scale_x = anim.sx0 + (anim.sx1 - anim.sx0) * p;
            anim.transformer->scale_y = anim.sy0 + (anim.sy1 - anim.sy0) * p;
            anim.transformer->translation_x = anim.tx0 + (anim.tx1 - anim.tx0) * p;
            anim.transformer->translation_y = anim.ty0 + (anim.ty1 - anim.ty0) * p;
        }

        damage_anim_views();

        if (!progression.running())
        {
            finish_animation();
        }
    };

    void finish_animation()
    {
        auto group = anim_group;

        for (auto& anim : anims)
        {
            if (!anim.view || !anim.transformer)
            {
                continue;
            }

            anim.view->damage();

            if (anim.ends_as_tab)
            {
                anim.transformer->scale_x = anim.sx1;
                anim.transformer->scale_y = anim.sy1;
                anim.transformer->translation_x = anim.tx1;
                anim.transformer->translation_y = anim.ty1;

                if (group)
                {
                    for (auto& tab : group->tabs)
                    {
                        if (tab.view == anim.view)
                        {
                            tab.tab_geometry = anim.final_tab_geometry;
                            break;
                        }
                    }
                }
            } else
            {
                /* Window ends full-size: drop the transformer and put it
                 * back into the normal window stack, at the front. */
                anim.view->get_transformed_node()->rem_transformer(transformer_name);
                unpin(anim.view);

                if (group)
                {
                    for (auto& tab : group->tabs)
                    {
                        if (tab.view == anim.view)
                        {
                            tab.transformer = nullptr;
                            break;
                        }
                    }
                }
            }

            anim.view->damage();
        }

        if ((current_op == op_t::UNTAB) && group)
        {
            for (auto& tab : group->tabs)
            {
                view_to_group.erase(tab.view);
            }

            group->tabs.clear();
            update_follow_hook();
        } else if (group)
        {
            /* The animation already placed everything exactly at its
             * target. Record the anchor's current visual box as the
             * baseline, so the follow hook only re-fits the bar once the
             * window actually moves again. */
            if (auto active = get_active(group))
            {
                if (active->view)
                {
                    group->last_anchor_box =
                        active->view->get_transformed_node()->get_bounding_box();
                }
            }
        }

        anims.clear();
        anim_group = nullptr;
        current_op = op_t::NONE;

        if (hook_set)
        {
            output->render->rem_effect(&frame_hook);
            hook_set = false;
        }
    }

    /* --------------------------- operations --------------------------- */

    bool tab_group_from(wayfire_toplevel_view anchor)
    {
        auto anchor_geom = anchor->get_geometry();
        auto group = std::make_shared<tab_group_t>();

        tab_t anchor_tab;
        anchor_tab.view = anchor;
        anchor_tab.active = true;
        group->tabs.push_back(anchor_tab);

        for (auto& view : output->wset()->get_views(
            wf::WSET_MAPPED_ONLY | wf::WSET_EXCLUDE_MINIMIZED | wf::WSET_CURRENT_WORKSPACE))
        {
            if ((view == anchor) || view_to_group.count(view))
            {
                continue;
            }

            if (!boxes_intersect(anchor_geom, view->get_geometry()))
            {
                continue;
            }

            tab_t tab;
            tab.view = view;
            group->tabs.push_back(tab);
        }

        if (group->tabs.size() < 2)
        {
            /* Nothing overlaps the window — no group to create. */
            return false;
        }

        for (auto& tab : group->tabs)
        {
            view_to_group[tab.view] = group;
        }

        update_follow_hook();
        auto rects = compute_tab_layout(group, anchor_geom);

        anims.clear();
        size_t i = 0;
        for (auto& tab : group->tabs)
        {
            if (tab.active)
            {
                continue;
            }

            const auto& rect = rects[i++];

            tab.transformer = std::make_shared<wf::scene::view_2d_transformer_t>(tab.view);
            tab.view->get_transformed_node()->add_transformer(
                tab.transformer, wf::TRANSFORMER_2D, transformer_name);
            pin_above(tab.view);

            anim_t anim;
            anim.view = tab.view;
            anim.transformer = tab.transformer;
            anim.sx0 = anim.sy0 = 1.0;
            anim.tx0 = anim.ty0 = 0.0;
            transform_for_rect(tab.view, rect, anim.sx1, anim.sy1, anim.tx1, anim.ty1);
            anim.ends_as_tab = true;
            anim.final_tab_geometry = rect;
            anims.push_back(anim);
        }

        wf::view_bring_to_front(anchor);
        start_animation(op_t::TAB, group);
        return true;
    }

    void untab_group(const std::shared_ptr<tab_group_t>& group)
    {
        anims.clear();
        for (auto& tab : group->tabs)
        {
            if (tab.active || !tab.transformer)
            {
                continue;
            }

            anim_t anim;
            anim.view = tab.view;
            anim.transformer = tab.transformer;
            anim.sx0 = tab.transformer->scale_x;
            anim.sy0 = tab.transformer->scale_y;
            anim.tx0 = tab.transformer->translation_x;
            anim.ty0 = tab.transformer->translation_y;
            anim.sx1 = anim.sy1 = 1.0;
            anim.tx1 = anim.ty1 = 0.0;
            anim.ends_as_tab = false;
            anims.push_back(anim);
        }

        if (anims.empty())
        {
            for (auto& tab : group->tabs)
            {
                view_to_group.erase(tab.view);
            }

            group->tabs.clear();
            update_follow_hook();
            return;
        }

        start_animation(op_t::UNTAB, group);
    }

    /**
     * Build the "grow @target to full size + re-flow the remaining tabs"
     * animation. @target must already be marked active and still carry
     * its transformer. Used by both tab switching and by promotion when
     * the visible window is closed.
     */
    void begin_switch(const std::shared_ptr<tab_group_t>& group,
        wayfire_toplevel_view target,
        const std::shared_ptr<wf::scene::view_2d_transformer_t>& target_transformer)
    {
        auto rects = compute_tab_layout(group, target->get_geometry());

        anims.clear();

        anim_t grow;
        grow.view = target;
        grow.transformer = target_transformer;
        grow.sx0 = target_transformer->scale_x;
        grow.sy0 = target_transformer->scale_y;
        grow.tx0 = target_transformer->translation_x;
        grow.ty0 = target_transformer->translation_y;
        grow.sx1 = grow.sy1 = 1.0;
        grow.tx1 = grow.ty1 = 0.0;
        grow.ends_as_tab = false;
        anims.push_back(grow);

        size_t i = 0;
        for (auto& tab : group->tabs)
        {
            if (tab.active)
            {
                continue;
            }

            if (i >= rects.size())
            {
                break;
            }

            const auto& rect = rects[i++];
            if (!tab.transformer)
            {
                continue;
            }

            anim_t anim;
            anim.view = tab.view;
            anim.transformer = tab.transformer;
            anim.sx0 = tab.transformer->scale_x;
            anim.sy0 = tab.transformer->scale_y;
            anim.tx0 = tab.transformer->translation_x;
            anim.ty0 = tab.transformer->translation_y;
            transform_for_rect(tab.view, rect, anim.sx1, anim.sy1, anim.tx1, anim.ty1);
            anim.ends_as_tab = true;
            anim.final_tab_geometry = rect;
            anims.push_back(anim);
        }

        wf::get_core().seat->focus_view(target);
        start_animation(op_t::SWITCH, group);
    }

    void switch_to_tab(const std::shared_ptr<tab_group_t>& group, wayfire_toplevel_view target)
    {
        auto old_active = get_active(group);
        if (!old_active || (old_active->view == target))
        {
            return;
        }

        tab_t *new_tab = nullptr;
        for (auto& tab : group->tabs)
        {
            if (tab.view == target)
            {
                new_tab = &tab;
                break;
            }
        }

        if (!new_tab || !new_tab->transformer)
        {
            return;
        }

        /* The old visible window becomes a thumbnail: transform + pin. */
        old_active->active = false;
        old_active->transformer =
            std::make_shared<wf::scene::view_2d_transformer_t>(old_active->view);
        old_active->view->get_transformed_node()->add_transformer(
            old_active->transformer, wf::TRANSFORMER_2D, transformer_name);
        pin_above(old_active->view);

        new_tab->active = true;
        begin_switch(group, target, new_tab->transformer);
    }

    /* --------------------------- callbacks ---------------------------- */

    wf::key_callback toggle_cb = [=] (const wf::keybinding_t&) -> bool
    {
        if (progression.running())
        {
            return true;
        }

        auto view = wf::toplevel_cast(wf::get_core().seat->get_active_view());
        if (!view)
        {
            return false;
        }

        auto it = view_to_group.find(view);
        if (it != view_to_group.end())
        {
            untab_group(it->second);
            return true;
        }

        return tab_group_from(view);
    };

    wf::button_callback click_cb = [=] (const wf::buttonbinding_t&) -> bool
    {
        if (progression.running())
        {
            return false;
        }

        auto cursor = wf::get_core().get_cursor_position();
        int x = (int)cursor.x;
        int y = (int)cursor.y;

        for (auto& [view, group] : view_to_group)
        {
            for (auto& tab : group->tabs)
            {
                if (!tab.active && point_inside(tab.tab_geometry, x, y))
                {
                    switch_to_tab(group, tab.view);
                    return true;
                }
            }
        }

        return false;
    };

    /**
     * The visible window moved or resized: move the hidden windows by the
     * same delta (the whole group travels together, like in Compiz) and
     * re-fit the tab bar. Runs on every frame of an interactive move.
     */
    wf::signal::connection_t<wf::view_geometry_changed_signal> on_geometry_changed =
        [=] (wf::view_geometry_changed_signal *ev)
    {
        if (self_move || progression.running())
        {
            return;
        }

        auto it = view_to_group.find(ev->view);
        if (it == view_to_group.end())
        {
            return;
        }

        auto group = it->second;
        auto active = get_active(group);
        if (!active || !active->view)
        {
            return;
        }

        if (ev->view == active->view)
        {
            auto new_geom = active->view->get_geometry();
            int dx = new_geom.x - ev->old_geometry.x;
            int dy = new_geom.y - ev->old_geometry.y;

            if (dx || dy)
            {
                self_move = true;
                for (auto& tab : group->tabs)
                {
                    if (tab.active)
                    {
                        continue;
                    }

                    auto g = tab.view->get_geometry();
                    tab.view->move(g.x + dx, g.y + dy);
                }

                self_move = false;
            }
        }

        apply_tab_layout(group);
    };

    wf::signal::connection_t<wf::view_unmapped_signal> on_unmapped =
        [=] (wf::view_unmapped_signal *ev)
    {
        auto it = view_to_group.find(ev->view);
        if (it == view_to_group.end())
        {
            return;
        }

        auto group = it->second;

        /* If this view is part of a running animation, snap the animation
         * to its end state before touching the group. */
        if (progression.running() && (anim_group == group))
        {
            finish_animation();
        }

        bool was_active = false;
        for (auto tab_it = group->tabs.begin(); tab_it != group->tabs.end(); ++tab_it)
        {
            if (tab_it->view == ev->view)
            {
                was_active = tab_it->active;
                if (tab_it->transformer)
                {
                    tab_it->view->get_transformed_node()->rem_transformer(transformer_name);
                }

                group->tabs.erase(tab_it);
                break;
            }
        }

        view_to_group.erase(ev->view);

        if (group->tabs.size() == 1)
        {
            /* A group of one is no group: restore the last member. */
            auto& last = group->tabs.front();
            if (last.transformer)
            {
                last.view->damage();
                last.view->get_transformed_node()->rem_transformer(transformer_name);
                last.transformer = nullptr;
                unpin(last.view);
                last.view->damage();
            }

            view_to_group.erase(last.view);
            group->tabs.clear();
            update_follow_hook();
            return;
        }

        if (was_active && !group->tabs.empty())
        {
            /* The visible window closed: promote the first tab, animated. */
            auto& promoted = group->tabs.front();
            if (promoted.transformer)
            {
                promoted.active = true;
                begin_switch(group, promoted.view, promoted.transformer);
            }
        } else
        {
            apply_tab_layout(group);
        }
    };

  public:
    void init() override
    {
        overlay_node = std::make_shared<tab_overlay_node_t>(output);
        wf::scene::add_front(
            wf::get_core().scene()->layers[(int)wf::scene::layer::WORKSPACE],
            overlay_node);

        output->add_key(toggle_key, &toggle_cb);
        output->add_button(click_binding, &click_cb);
        output->connect(&on_geometry_changed);
        wf::get_core().connect(&on_unmapped);
        progression.set(0, 0);
    }

    void fini() override
    {
        if (!anims.empty())
        {
            finish_animation();
        }

        output->rem_binding(&toggle_cb);
        output->rem_binding(&click_cb);
        on_geometry_changed.disconnect();
        on_unmapped.disconnect();

        /* Restore every tabbed view. */
        std::vector<std::shared_ptr<tab_group_t>> groups;
        for (auto& [view, group] : view_to_group)
        {
            if (std::find(groups.begin(), groups.end(), group) == groups.end())
            {
                groups.push_back(group);
            }
        }

        for (auto& group : groups)
        {
            for (auto& tab : group->tabs)
            {
                if (tab.transformer)
                {
                    tab.view->damage();
                    tab.view->get_transformed_node()->rem_transformer(transformer_name);
                    tab.transformer = nullptr;
                    unpin(tab.view);
                    tab.view->damage();
                }
            }

            group->tabs.clear();
        }

        view_to_group.clear();
        update_follow_hook();

        wf::scene::remove_child(overlay_node);
        overlay_node = nullptr;
    }
};

class wayfire_tab_group_global : public wf::plugin_interface_t,
    public wf::per_output_tracker_mixin_t<wayfire_tab_group>
{
  public:
    void init() override
    {
        this->init_output_tracking();
    }

    void fini() override
    {
        this->fini_output_tracking();
    }
};

DECLARE_WAYFIRE_PLUGIN(wayfire_tab_group_global);
