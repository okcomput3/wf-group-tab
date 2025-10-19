#include <memory>
#include <set>
#include <map>
#include <vector>
#include <wayfire/plugin.hpp>
#include <wayfire/per-output-plugin.hpp>
#include <wayfire/output.hpp>
#include <wayfire/core.hpp>
#include <wayfire/view.hpp>
#include <wayfire/toplevel-view.hpp>
#include <wayfire/seat.hpp>
#include <wayfire/signal-definitions.hpp>
#include <wayfire/util/log.hpp>
#include <wayfire/util/duration.hpp>
#include <wayfire/view-transform.hpp>
#include <wayfire/render-manager.hpp>
#include <wayfire/scene-operations.hpp>
#include <wayfire/opengl.hpp>
#include <wayfire/view-helpers.hpp>

// Helper functions
bool boxes_intersect(const wlr_box& a, const wlr_box& b)
{
    return !(b.x >= a.x + a.width || a.x >= b.x + b.width ||
             b.y >= a.y + a.height || a.y >= b.y + b.height);
}

bool point_inside(const wf::geometry_t& geom, int x, int y)
{
    return x >= geom.x && x < geom.x + geom.width &&
           y >= geom.y && y < geom.y + geom.height;
}

// Represents a single window within a group
struct group_member_t
{
    wayfire_view view;
    std::shared_ptr<wf::scene::view_2d_transformer_t> transformer;
    bool is_preview = false;
    wf::geometry_t original_geometry; // The view's actual size and position
    wf::geometry_t preview_geometry;  // The size of the preview thumbnail
    
    group_member_t() = default;
    group_member_t(const group_member_t&) = delete;
    group_member_t& operator=(const group_member_t&) = delete;
    group_member_t(group_member_t&&) = default;
    group_member_t& operator=(group_member_t&&) = default;
};

// Represents a collection of grouped windows
struct window_group_t
{
    std::vector<group_member_t> members;
};

// Describes the role of a view in the current animation
enum class animation_type_t
{
    SWAP,
    REPOSITION,
    GATHER,
    SCATTER
};

// Animation data for a single view during transition
struct animation_data_t
{
    wayfire_view view;
    std::shared_ptr<wf::scene::view_2d_transformer_t> transformer;
    
    double start_scale_x, start_scale_y;
    double start_trans_x, start_trans_y;
    double target_scale_x, target_scale_y;
    double target_trans_x, target_trans_y;
    
    bool will_be_preview;
    wf::geometry_t original_geometry;
    wf::geometry_t preview_geometry;
    
    animation_type_t type;
};

class wayfire_group : public wf::per_output_plugin_instance_t
{
private:
    wf::option_wrapper_t<int> preview_size{"group/preview_size"};
    wf::option_wrapper_t<int> preview_margin{"group/preview_margin"};
    wf::option_wrapper_t<wf::keybinding_t> group_key{"group/toggle"};
    wf::option_wrapper_t<wf::buttonbinding_t> click_binding{"group/click"};
    wf::option_wrapper_t<wf::animation_description_t> animation_duration{"group/duration"};

    std::map<wayfire_view, std::shared_ptr<window_group_t>> view_to_group_map;
    std::string transformer_name = "group-transform";
    
    std::vector<animation_data_t> animating_views;
    wf::animation::simple_animation_t progression{animation_duration};
    bool hook_set = false;
    wf::output_t *animation_output;

    wf::key_callback group_key_callback = [=](const wf::keybinding_t&) -> bool
    {
        if (progression.running()) return true;
        auto focused_view = wf::get_core().seat->get_active_view();
        if (!focused_view) return false;

        if (view_to_group_map.count(focused_view)) {
            ungroup_view(focused_view);
        } else {
            create_group_from_focused(focused_view);
        }
        return true;
    };

    wf::button_callback click_callback = [=](const wf::buttonbinding_t&) -> bool
    {
        if (progression.running()) return true;
        auto cursor = wf::get_core().get_cursor_position();
        return handle_preview_click(cursor.x, cursor.y);
    };

    wf::geometry_t calculate_preview_size(const wf::geometry_t& view_geom)
    {
        wf::geometry_t preview_geom;
        if (view_geom.width > view_geom.height) {
            preview_geom.width = preview_size;
            preview_geom.height = (view_geom.height * (int)preview_size) / view_geom.width;
        } else {
            preview_geom.height = preview_size;
            preview_geom.width = (view_geom.width * (int)preview_size) / view_geom.height;
        }
        return preview_geom;
    }

    group_member_t* get_normal_member(std::shared_ptr<window_group_t> group)
    {
        if (!group) return nullptr;
        for (auto& member : group->members) {
            if (!member.is_preview) return &member;
        }
        return nullptr;
    }

    void start_animation()
    {
        if (!hook_set) {
            animation_output = output;
            animation_output->render->add_effect(&group_animation_hook, wf::OUTPUT_EFFECT_PRE);
            hook_set = true;
        }
        progression.animate(0, 1);
    }

    void update_preview_positions(std::shared_ptr<window_group_t> group)
    {
        if (!group || group->members.empty()) return;

        auto normal_member = get_normal_member(group);
        if (!normal_member || !normal_member->view) return;

        auto normal_toplevel = wf::toplevel_cast(normal_member->view);
        if (!normal_toplevel) return;

        auto normal_geom = normal_toplevel->get_geometry();
        int current_y = normal_geom.y + preview_margin;

        wf::view_bring_to_front(normal_member->view);

        for (auto& member : group->members) {
            if (member.is_preview) {
                auto toplevel = wf::toplevel_cast(member.view);
                if (!toplevel || !member.transformer) continue;

                member.preview_geometry.x = normal_geom.x + normal_geom.width - member.preview_geometry.width - preview_margin;
                member.preview_geometry.y = current_y;
                
                double scale = member.transformer->scale_x;
                double x_after_scale = member.original_geometry.x + (member.original_geometry.width * (1.0 - scale)) / 2.0;
                double y_after_scale = member.original_geometry.y + (member.original_geometry.height * (1.0 - scale)) / 2.0;

                member.transformer->translation_x = member.preview_geometry.x - x_after_scale;
                member.transformer->translation_y = member.preview_geometry.y - y_after_scale;
                
                wf::view_bring_to_front(member.view);
                current_y += member.preview_geometry.height + preview_margin;
            }
        }
    }

    bool handle_preview_click(int x, int y)
    {
        for (auto& [view, group] : view_to_group_map) {
            for (auto& member : group->members) {
                if (member.is_preview && point_inside(member.preview_geometry, x, y)) {
                    switch_to_window_animated(member, group);
                    return true;
                }
            }
            return false;
        }
        return false;
    }

    void switch_to_window_animated(group_member_t& target, std::shared_ptr<window_group_t> group)
    {
        if (!target.view || !target.is_preview || !group) return;
        auto current_anchor = get_normal_member(group);
        if (!current_anchor || !current_anchor->view) return;

        animating_views.clear();

        animation_data_t target_anim;
        target_anim.view = target.view;
        target_anim.transformer = target.transformer;
        target_anim.original_geometry = target.original_geometry;
        target_anim.preview_geometry = target.preview_geometry;
        target_anim.will_be_preview = false;
        target_anim.start_scale_x = target.transformer->scale_x;
        target_anim.start_scale_y = target.transformer->scale_y;
        target_anim.start_trans_x = target.transformer->translation_x;
        target_anim.start_trans_y = target.transformer->translation_y;
        target_anim.target_scale_x = 1.0;
        target_anim.target_scale_y = 1.0;
        target_anim.target_trans_x = 0.0;
        target_anim.target_trans_y = 0.0;
        target_anim.type = animation_type_t::SWAP;

        animation_data_t anchor_anim;
        anchor_anim.view = current_anchor->view;
        anchor_anim.original_geometry = current_anchor->original_geometry;
        anchor_anim.will_be_preview = true;
        anchor_anim.preview_geometry = calculate_preview_size(anchor_anim.original_geometry);
        anchor_anim.type = animation_type_t::SWAP;
        anchor_anim.transformer = std::make_shared<wf::scene::view_2d_transformer_t>(anchor_anim.view);
        anchor_anim.view->get_transformed_node()->add_transformer(anchor_anim.transformer, wf::TRANSFORMER_2D, transformer_name);
        anchor_anim.start_scale_x = 1.0;
        anchor_anim.start_scale_y = 1.0;
        anchor_anim.start_trans_x = 0.0;
        anchor_anim.start_trans_y = 0.0;
        anchor_anim.target_scale_x = (double)anchor_anim.preview_geometry.width / anchor_anim.original_geometry.width;
        anchor_anim.target_scale_y = (double)anchor_anim.preview_geometry.height / anchor_anim.original_geometry.height;

        animating_views.push_back(target_anim);
        animating_views.push_back(anchor_anim);

        for (auto& member : group->members)
        {
            if ((member.view == target.view) || (member.view == current_anchor->view)) continue;
            if (member.is_preview)
            {
                animation_data_t other_anim;
                other_anim.view = member.view;
                other_anim.transformer = member.transformer;
                other_anim.original_geometry = member.original_geometry;
                other_anim.preview_geometry = member.preview_geometry;
                other_anim.will_be_preview = true;
                other_anim.type = animation_type_t::REPOSITION;
                other_anim.start_scale_x = member.transformer->scale_x;
                other_anim.start_scale_y = member.transformer->scale_y;
                other_anim.start_trans_x = member.transformer->translation_x;
                other_anim.start_trans_y = member.transformer->translation_y;
                other_anim.target_scale_x = member.transformer->scale_x;
                other_anim.target_scale_y = member.transformer->scale_y;
                animating_views.push_back(other_anim);
            }
        }

        calculate_animation_targets(group, target.view);
        start_animation();
        wf::get_core().seat->focus_view(target.view);
    }

    void calculate_animation_targets(std::shared_ptr<window_group_t> group, wayfire_view new_anchor)
    {
        if (!group || group->members.empty()) return;
        group_member_t* new_anchor_member = nullptr;
        for (auto& member : group->members) {
            if (member.view == new_anchor) {
                new_anchor_member = &member;
                break;
            }
        }
        if (!new_anchor_member) return;

        auto normal_geom = new_anchor_member->original_geometry;
        int current_y = normal_geom.y + preview_margin;

        for (auto& anim_data : animating_views) {
            if (anim_data.view == new_anchor) {
                anim_data.target_scale_x = 1.0;
                anim_data.target_scale_y = 1.0;
                anim_data.target_trans_x = 0.0;
                anim_data.target_trans_y = 0.0;
            } else {
                wf::geometry_t final_pos;
                final_pos.x = normal_geom.x + normal_geom.width - anim_data.preview_geometry.width - preview_margin;
                final_pos.y = current_y;

                double scale = anim_data.target_scale_x;
                double x_after_scale = anim_data.original_geometry.x + (anim_data.original_geometry.width * (1.0 - scale)) / 2.0;
                double y_after_scale = anim_data.original_geometry.y + (anim_data.original_geometry.height * (1.0 - scale)) / 2.0;

                anim_data.target_trans_x = final_pos.x - x_after_scale;
                anim_data.target_trans_y = final_pos.y - y_after_scale;
                
                current_y += anim_data.preview_geometry.height + preview_margin;
            }
        }
    }

    bool step_animation()
    {
        if (animating_views.empty()) return false;

        double progress = progression.progress();
        progress = progress * progress * (3.0 - 2.0 * progress);

        for (auto& anim : animating_views) {
            if (!anim.transformer) continue;

            anim.transformer->translation_x = anim.start_trans_x + (anim.target_trans_x - anim.start_trans_x) * progress;
            anim.transformer->translation_y = anim.start_trans_y + (anim.target_trans_y - anim.start_trans_y) * progress;

            if (anim.type == animation_type_t::REPOSITION) {
                double scale_multiplier = (progress < 0.5) ? (1.0 - (progress * 2.0)) : ((progress - 0.5) * 2.0);
                anim.transformer->scale_x = anim.start_scale_x * scale_multiplier;
                anim.transformer->scale_y = anim.start_scale_y * scale_multiplier;
            } else { // SWAP, GATHER, SCATTER
                anim.transformer->scale_x = anim.start_scale_x + (anim.target_scale_x - anim.start_scale_x) * progress;
                anim.transformer->scale_y = anim.start_scale_y + (anim.target_scale_y - anim.start_scale_y) * progress;
            }
        }

        return progression.running();
    }

    void finish_animation()
    {
        if (animating_views.empty()) return;

        wayfire_view sample_view = animating_views.front().view;
        animation_type_t finished_type = animating_views.front().type;
        
        auto group_it = view_to_group_map.find(sample_view);
        std::shared_ptr<window_group_t> group = (group_it == view_to_group_map.end()) ? nullptr : group_it->second;

        if (group) {
            for (auto& anim : animating_views) {
                for (auto& member : group->members) {
                    if (member.view == anim.view) {
                        member.original_geometry = anim.original_geometry;
                        if (anim.will_be_preview) {
                            member.is_preview = true;
                            member.transformer = anim.transformer;
                            member.preview_geometry = anim.preview_geometry;
                        } else {
                            member.is_preview = false;
                            if (member.transformer) {
                                member.view->get_transformed_node()->rem_transformer(transformer_name);
                                member.transformer = nullptr;
                            }
                        }
                        break;
                    }
                }
            }
        }

        if (finished_type == animation_type_t::SCATTER && group) {
            std::vector<wayfire_view> members_to_erase;
            for (auto& member : group->members) {
                members_to_erase.push_back(member.view);
            }
            for (auto& v : members_to_erase) {
                view_to_group_map.erase(v);
            }
            group->members.clear();
        } else if (group) {
            update_preview_positions(group);
        }

        animating_views.clear();
        if (hook_set) {
            animation_output->render->rem_effect(&group_animation_hook);
            hook_set = false;
        }
    }

    void damage_animation_views()
    {
        for (auto& anim : animating_views) {
            if (anim.view) anim.view->damage();
        }
    }

    wf::effect_hook_t group_animation_hook = [=]()
    {
        damage_animation_views();
        if (!step_animation()) {
            finish_animation();
        }
        damage_animation_views();
    };

public:
    void init() override
    {
        output->add_key(group_key, &group_key_callback);
        output->add_button(click_binding, &click_callback);
        wf::get_core().connect(&view_mapped);
        wf::get_core().connect(&view_unmapped);
        progression.set(0, 0);
        
        for (auto& view : wf::get_core().get_all_views()) {
            if (view->is_mapped()) {
                 view->connect(&on_view_geometry_changed);
                 view->connect(&view_activated);
            }
        }
    }

    void animate_group_creation(std::shared_ptr<window_group_t> group, wayfire_view anchor_view)
    {
        animating_views.clear();
        auto anchor_toplevel = wf::toplevel_cast(anchor_view);
        if (!anchor_toplevel) return;
        auto anchor_geom = anchor_toplevel->get_geometry();
        int current_y = anchor_geom.y + preview_margin;

        for (auto& member : group->members) {
            if (member.view == anchor_view) continue;
            auto toplevel = wf::toplevel_cast(member.view);
            if (!toplevel) continue;

            animation_data_t anim;
            anim.view = member.view;
            anim.original_geometry = toplevel->get_geometry();
            anim.preview_geometry = calculate_preview_size(anim.original_geometry);
            anim.will_be_preview = true;
            anim.type = animation_type_t::GATHER;
            anim.transformer = std::make_shared<wf::scene::view_2d_transformer_t>(member.view);
            member.view->get_transformed_node()->add_transformer(anim.transformer, wf::TRANSFORMER_2D, transformer_name);

            anim.start_scale_x = 1.0;
            anim.start_scale_y = 1.0;
            anim.start_trans_x = 0.0;
            anim.start_trans_y = 0.0;

            anim.target_scale_x = (double)anim.preview_geometry.width / anim.original_geometry.width;
            anim.target_scale_y = (double)anim.preview_geometry.height / anim.original_geometry.height;

            wf::geometry_t final_pos;
            final_pos.x = anchor_geom.x + anchor_geom.width - anim.preview_geometry.width - preview_margin;
            final_pos.y = current_y;

            double x_after_scale = anim.original_geometry.x + (anim.original_geometry.width * (1.0 - anim.target_scale_x)) / 2.0;
            double y_after_scale = anim.original_geometry.y + (anim.original_geometry.height * (1.0 - anim.target_scale_y)) / 2.0;

            anim.target_trans_x = final_pos.x - x_after_scale;
            anim.target_trans_y = final_pos.y - y_after_scale;
            
            animating_views.push_back(anim);
            current_y += anim.preview_geometry.height + preview_margin;
        }

        start_animation();
    }

    void animate_group_dissolution(std::shared_ptr<window_group_t> group)
    {
        animating_views.clear();
        for (auto& member : group->members) {
            if (!member.is_preview || !member.transformer) continue;

            animation_data_t anim;
            anim.view = member.view;
            anim.original_geometry = member.original_geometry;
            anim.will_be_preview = false;
            anim.type = animation_type_t::SCATTER;
            anim.transformer = member.transformer;
            
            anim.start_scale_x = member.transformer->scale_x;
            anim.start_scale_y = member.transformer->scale_y;
            anim.start_trans_x = member.transformer->translation_x;
            anim.start_trans_y = member.transformer->translation_y;

            anim.target_scale_x = 1.0;
            anim.target_scale_y = 1.0;
            anim.target_trans_x = 0.0;
            anim.target_trans_y = 0.0;
            
            animating_views.push_back(anim);
        }

        if (animating_views.empty()) {
            for (auto& member : group->members) view_to_group_map.erase(member.view);
            group->members.clear();
            return;
        }
        
        start_animation();
    }

    void create_group_from_focused(wayfire_view anchor_view)
    {
        auto toplevel_anchor = wf::toplevel_cast(anchor_view);
        if (!toplevel_anchor) return;

        auto new_group = std::make_shared<window_group_t>();
        auto anchor_geometry = toplevel_anchor->get_geometry();

        group_member_t anchor_member;
        anchor_member.view = anchor_view;
        anchor_member.original_geometry = anchor_geometry;
        anchor_member.is_preview = false;
        new_group->members.emplace_back(std::move(anchor_member));
        view_to_group_map[anchor_view] = new_group;

        for (auto& view : wf::get_core().get_all_views()) {
            auto toplevel_other = wf::toplevel_cast(view);
            if (!toplevel_other || view == anchor_view || !view->is_mapped()) continue;

            auto view_geometry = toplevel_other->get_geometry();
            if (boxes_intersect(anchor_geometry, view_geometry)) {
                group_member_t member;
                member.view = view;
                member.original_geometry = view_geometry;
                member.is_preview = false;
                new_group->members.emplace_back(std::move(member));
                view_to_group_map[view] = new_group;
            }
        }
        
        // --- START OF MODIFICATION ---
        // Bring all views that will be part of the group to the front
        // to ensure they are visible during the "Gather" animation.
        // The anchor is brought to the front first to establish the base layer.
        wf::view_bring_to_front(anchor_view);
        for (auto& member : new_group->members) {
            if (member.view != anchor_view) {
                wf::view_bring_to_front(member.view);
            }
        }
        // --- END OF MODIFICATION ---
        
        animate_group_creation(new_group, anchor_view);
    }

    void ungroup_view(wayfire_view view)
    {
        if (!view_to_group_map.count(view)) return;
        auto group = view_to_group_map[view];
        animate_group_dissolution(group);
    }

    wf::signal::connection_t<wf::view_geometry_changed_signal> on_view_geometry_changed =
        [=](wf::view_geometry_changed_signal *ev)
    {
        if (progression.running()) return;
        if (view_to_group_map.count(ev->view)) {
            auto group = view_to_group_map[ev->view];
            auto normal_member = get_normal_member(group);
            if (normal_member && (normal_member->view == ev->view)) {
                auto toplevel = wf::toplevel_cast(normal_member->view);
                if (toplevel) normal_member->original_geometry = toplevel->get_geometry();
                update_preview_positions(group);
            }
        }
    };

    wf::signal::connection_t<wf::view_activated_state_signal> view_activated =
        [=](wf::view_activated_state_signal *ev)
    {
        if (view_to_group_map.count(ev->view)) {
            auto group = view_to_group_map[ev->view];
            auto normal_member = get_normal_member(group);
            if (normal_member && (normal_member->view == ev->view)) {
                for (auto& member : group->members) {
                    if (member.is_preview) wf::view_bring_to_front(member.view);
                }
            }
        }
    };

    wf::signal::connection_t<wf::view_mapped_signal> view_mapped =
        [=](wf::view_mapped_signal *ev) {
            ev->view->connect(&on_view_geometry_changed);
            ev->view->connect(&view_activated);
        };

    wf::signal::connection_t<wf::view_unmapped_signal> view_unmapped =
        [=](wf::view_unmapped_signal *ev) {
            if (view_to_group_map.count(ev->view)) {
                auto group = view_to_group_map[ev->view];
                bool anchor_closed = (get_normal_member(group)->view == ev->view);
                
                view_to_group_map.erase(ev->view);
                group->members.erase(
                    std::remove_if(group->members.begin(), group->members.end(),
                        [=](const group_member_t& member) { return member.view == ev->view; }),
                    group->members.end()
                );
                
                if (group->members.size() <= 1) {
                    if (!group->members.empty()) ungroup_view(group->members.front().view);
                } else {
                    if (anchor_closed) {
                        group->members.front().is_preview = false;
                    }
                    update_preview_positions(group);
                }
            }
        };

    void fini() override
    {
        finish_animation(); 
        output->rem_binding(&group_key_callback);
        output->rem_binding(&click_callback);
        
        std::vector<wayfire_view> all_grouped_views;
        for (const auto& [view, group] : view_to_group_map) {
            all_grouped_views.push_back(view);
        }
        for (auto& view : all_grouped_views) {
            if (view_to_group_map.count(view)) {
                auto group = view_to_group_map[view];
                for (auto& member : group->members) {
                    if (member.transformer) {
                         member.view->get_transformed_node()->rem_transformer(transformer_name);
                         member.transformer = nullptr;
                    }
                }
                view_to_group_map.erase(view);
            }
        }

        view_mapped.disconnect();
        view_unmapped.disconnect();
        on_view_geometry_changed.disconnect();
        view_activated.disconnect();
        view_to_group_map.clear();
    }
};

class wayfire_group_global : public wf::plugin_interface_t,
    public wf::per_output_tracker_mixin_t<wayfire_group>
{
public:
    void init() override { this->init_output_tracking(); }
    void fini() override { this->fini_output_tracking(); }
};

DECLARE_WAYFIRE_PLUGIN(wayfire_group_global);