#include "GLGizmoMeshBoolean.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/ImGuiWrapper.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "libslic3r/BrushStroke.hpp"
#include "libslic3r/MeshBoolean.hpp"
#include "libslic3r/Triangulation.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/BitmapCache.hpp"

#include <GL/glew.h>

#include <cmath>
#include <thread>

#ifndef IMGUI_DEFINE_MATH_OPERATORS
#define IMGUI_DEFINE_MATH_OPERATORS
#endif
#include <imgui/imgui_internal.h>

#include <algorithm>
namespace Slic3r {
namespace GUI {

static const std::string warning_text = _u8L("The cut could not be made in this part");
static std::atomic<bool> boolean_preview_worker_active{ false };

static ModelVolume* find_volume(const ModelObject& object, const ObjectID& id)
{
    const auto it = std::find_if(object.volumes.begin(), object.volumes.end(),
        [&id](const ModelVolume* volume) { return volume->id() == id; });
    return it == object.volumes.end() ? nullptr : *it;
}

static void delete_volume(ModelObject& object, const ModelVolume* volume)
{
    const auto it = std::find(object.volumes.begin(), object.volumes.end(), volume);
    if (it != object.volumes.end())
        object.delete_volume(size_t(it - object.volumes.begin()));
}

// With one part left, its settings belong to the object.
static void move_single_part_config_to_object(ModelObject& object)
{
    if (object.volumes.size() != 1 || object.volumes.front()->config.empty())
        return;
    object.config.apply(object.volumes.front()->config);
    object.volumes.front()->config.reset();
}

GLGizmoMeshBoolean::GLGizmoMeshBoolean(GLCanvas3D& parent, const std::string& icon_filename, unsigned int sprite_id)
    : GLGizmoBase(parent, icon_filename, sprite_id)
{
}

GLGizmoMeshBoolean::~GLGizmoMeshBoolean() 
{
    if (m_preview_work)
        m_preview_work->cancelled.store(true, std::memory_order_release);
    m_preview_work.reset();
}

bool GLGizmoMeshBoolean::Preview::empty() const
{
    return std::all_of(parts.begin(), parts.end(),
        [](const PreviewPart& part) { return part.unchanged || part.mesh.empty(); });
}

void GLGizmoMeshBoolean::show_warning(const std::string& text)
{
    close_warning();
    m_shown_warning = text;
    wxGetApp().notification_manager()->push_plater_warning_notification(text);
}

void GLGizmoMeshBoolean::close_warning()
{
    if (m_shown_warning.empty())
        return;
    wxGetApp().notification_manager()->close_plater_warning_notification(m_shown_warning);
    m_shown_warning.clear();
}

const ModelObject* GLGizmoMeshBoolean::selected_object() const
{
    return m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
}

int GLGizmoMeshBoolean::count_model_parts(const ModelObject& object)
{
    return int(std::count_if(object.volumes.begin(), object.volumes.end(),
        [](const ModelVolume* volume) { return volume->is_model_part(); }));
}

bool GLGizmoMeshBoolean::cuts_all_parts() const
{
    const ModelObject* object = selected_object();
    return m_operation_mode == MeshBooleanOperation::Difference && object &&
           (m_settings.cut_all_parts || count_model_parts(*object) == 1);
}

std::vector<ModelVolume*> GLGizmoMeshBoolean::target_volumes() const
{
    if (!cuts_all_parts())
        return m_src.mv ? std::vector<ModelVolume*>{ m_src.mv } : std::vector<ModelVolume*>{};
    std::vector<ModelVolume*> targets;
    for (ModelVolume* volume : selected_object()->volumes)
        if (volume->is_model_part() && (m_settings.cutter_kind != CutterKind::Shape || volume != m_tool.mv))
            targets.push_back(volume);
    return targets;
}

void GLGizmoMeshBoolean::ensure_source_volume()
{
    if (m_src.mv || m_preview || m_preview_work)
        return;
    const std::vector<ModelVolume*> targets = target_volumes();
    if (targets.empty())
        return;
    const ModelVolumePtrs& volumes = selected_object()->volumes;
    m_src.trafo = targets.front()->get_matrix();
    m_src.volume_idx = int(std::find(volumes.begin(), volumes.end(), targets.front()) - volumes.begin());
    set_src_volume(targets.front());
}

void GLGizmoMeshBoolean::select_cutter(int volume_idx)
{
    ModelVolume* volume = selected_object()->volumes[volume_idx];
    m_tool.trafo = volume->get_matrix();
    m_tool.volume_idx = volume_idx;
    set_tool_volume(volume);
}

bool GLGizmoMeshBoolean::cut_with_shape(bool apply_on_completion)
{
    if (!m_tool.mv)
        return false;
    ensure_source_volume();
    return create_preview("A_NOT_B", m_tool.mv->is_negative_volume() || m_diff_delete_input, apply_on_completion);
}

void GLGizmoMeshBoolean::add_shape(const std::string& type_name)
{
    // After this frame: adding a part changes the selection, which closes this tool, and may open a dialog.
    wxGetApp().CallAfter([type_name]() {
        GLCanvas3D* canvas = wxGetApp().plater()->get_view3D_canvas3D();
        if (!canvas->get_selection().is_single_full_instance())
            return;
        wxGetApp().obj_list()->load_generic_subobject(type_name, ModelVolumeType::NEGATIVE_VOLUME);
        GLGizmosManager& gizmos = canvas->get_gizmos_manager();
        if (gizmos.get_current_type() != GLGizmosManager::Move)
            gizmos.open_gizmo(GLGizmosManager::Move);
    });
}

void GLGizmoMeshBoolean::cut_with_selected_part(RemovedPiece removed_piece)
{
    GLCanvas3D* canvas = wxGetApp().plater()->get_view3D_canvas3D();
    Selection& selection = canvas->get_selection();
    if (!selection.is_single_volume_or_modifier())
        return;
    const GLVolume* gl_volume = selection.get_first_volume();
    const ModelVolume* volume = gl_volume ? get_model_volume(*gl_volume, selection.get_model()->objects) : nullptr;
    if (!volume)
        return;
    const ObjectID cutter_id = volume->id();

    GLGizmosManager& gizmos = canvas->get_gizmos_manager();
    gizmos.reset_all_states();
    // The tool works on a whole object.
    selection.add_instance(gl_volume->object_idx(), gl_volume->instance_idx());
    wxGetApp().obj_list()->update_selections();

    auto* gizmo = dynamic_cast<GLGizmoMeshBoolean*>(gizmos.get_gizmo(GLGizmosManager::MeshBoolean));
    if (!gizmo || !gizmos.open_gizmo(GLGizmosManager::MeshBoolean))
        return;
    gizmo->m_menu_cut = MenuCut{ cutter_id, gizmo->m_settings };
    gizmo->m_settings = Settings();
    gizmo->m_settings.removed_piece = removed_piece;
    canvas->set_as_dirty();
    canvas->request_extra_frame();
}

void GLGizmoMeshBoolean::start_menu_cut()
{
    m_menu_cut->started = true;
    const ModelVolumePtrs& volumes = selected_object()->volumes;
    const auto it = std::find_if(volumes.begin(), volumes.end(),
        [this](const ModelVolume* volume) { return volume->id() == m_menu_cut->cutter_id; });
    if (it == volumes.end())
        return;
    select_cutter(int(it - volumes.begin()));
    cut_with_shape(true);
}

bool GLGizmoMeshBoolean::gizmo_event(SLAGizmoEventType action, const Vec2d& mouse_position, bool shift_down, bool alt_down, bool control_down) 
{
    const bool brush_mode = m_operation_mode == MeshBooleanOperation::Difference && m_settings.cutter_kind == CutterKind::Brush;
    const bool polygon_mode = m_operation_mode == MeshBooleanOperation::Difference && m_settings.cutter_kind == CutterKind::Polygon;
    if (action == SLAGizmoEventType::Escape) {
        if (!polygon_mode || m_polygon_points.empty())
            return false;
        m_polygon_points.clear();
        m_parent.set_as_dirty();
        return true;
    }
    if (action == SLAGizmoEventType::LeftDown && polygon_mode) {
        if (m_preview || m_preview_work)
            return true;
        if (!m_polygon_points.empty()) {
            if ((mouse_position - m_polygon_points.back()).squaredNorm() > 16.0)
                m_polygon_points.push_back(mouse_position);
            m_parent.set_as_dirty();
            return true;
        }
    }
    if (brush_mode && action == SLAGizmoEventType::LeftUp) {
        if (m_brush_stroke_active) {
            m_brush_stroke_active = false;
            if (!control_down && m_src.mv && !m_brush_stroke_points.empty()) {
                ++m_cutter_revision;
                create_preview("A_NOT_B", false);
            }
            m_brush_stroke_points.clear();
            m_parent.set_as_dirty();
        }
        return true;
    }

    if (action == SLAGizmoEventType::LeftDown ||
        (brush_mode && action == SLAGizmoEventType::Dragging && m_brush_stroke_active)) {
        const ModelObject* mo = m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
        if (mo == nullptr)
            return true;
        const int instance_idx = m_parent.get_selection().get_instance_idx();
        if (instance_idx < 0 || size_t(instance_idx) >= mo->instances.size())
            return true;
        const ModelInstance* mi = mo->instances[instance_idx];
        std::vector<Transform3d> trafo_matrices;
        for (const ModelVolume* mv : mo->volumes) {
            //if (mv->is_model_part()) { 
                trafo_matrices.emplace_back(mi->get_transformation().get_matrix() * mv->get_matrix()); 
            //}
        }

        const Camera& camera = wxGetApp().plater()->get_camera();
        Vec3f  normal = Vec3f::Zero();
        Vec3f  hit = Vec3f::Zero();
        size_t facet = 0;
        Vec3f  closest_hit = Vec3f::Zero();
        double closest_hit_squared_distance = std::numeric_limits<double>::max();
        int    closest_hit_mesh_id = -1;

        const auto find_raycaster = [this](const ModelVolume* volume) -> const MeshRaycaster* {
            if (m_c->raycaster() != nullptr)
                for (const MeshRaycaster* raycaster : m_c->raycaster()->raycasters())
                    if (raycaster->get_aabb_mesh().get_triangle_mesh() == &volume->mesh().its)
                        return raycaster;
            return nullptr;
        };

        // Cast a ray on all meshes, pick the closest hit and save it for the respective mesh
        for (int mesh_id = 0; mesh_id < int(trafo_matrices.size()); ++mesh_id) {
            // Clicking the model must not turn it into the cutter; the list in the panel can.
            const bool pick_model = brush_mode || polygon_mode || m_selecting_state != MeshBooleanSelectingState::SelectTool;
            if (pick_model != mo->volumes[mesh_id]->is_model_part())
                continue;
            // Building a raycaster of a dense part takes a noticeable while, which a brush stroke would pay for on every
            // mouse move. The tool keeps one of each model part.
            std::unique_ptr<MeshRaycaster> own_raycaster;
            const MeshRaycaster*           part_raycaster = mo->volumes[mesh_id]->is_model_part() ? find_raycaster(mo->volumes[mesh_id]) : nullptr;
            if (part_raycaster == nullptr) {
                own_raycaster  = std::make_unique<MeshRaycaster>(mo->volumes[mesh_id]->mesh_ptr());
                part_raycaster = own_raycaster.get();
            }
            const MeshRaycaster& mesh_raycaster = *part_raycaster;
            const auto* clipping_plane = m_c->object_clipper()->get_clipping_plane();
            const bool has_hit = polygon_mode
                ? mesh_raycaster.closest_hit(mouse_position, trafo_matrices[mesh_id], camera, hit, normal, clipping_plane)
                : mesh_raycaster.unproject_on_mesh(mouse_position, trafo_matrices[mesh_id], camera, hit, normal, clipping_plane, &facet);
            if (has_hit) {
                // Is this hit the closest to the camera so far?
                double hit_squared_distance = (camera.get_position() - trafo_matrices[mesh_id] * hit.cast<double>()).squaredNorm();
                if (hit_squared_distance < closest_hit_squared_distance) {
                    closest_hit_squared_distance = hit_squared_distance;
                    closest_hit_mesh_id = mesh_id;
                    closest_hit = hit;
                }
            }
        }

        if (polygon_mode && closest_hit_mesh_id < 0) {
            auto source = std::find(mo->volumes.begin(), mo->volumes.end(), m_src.mv);
            if (source == mo->volumes.end() || !(*source)->is_model_part())
                source = std::find_if(mo->volumes.begin(), mo->volumes.end(),
                    [](const ModelVolume* volume) { return volume->is_model_part(); });
            if (source != mo->volumes.end())
                closest_hit_mesh_id = int(source - mo->volumes.begin());
        }

        if (closest_hit_mesh_id < 0)
            return true;

        if (polygon_mode) {
            m_src.trafo = mo->volumes[closest_hit_mesh_id]->get_matrix();
            m_src.volume_idx = closest_hit_mesh_id;
            set_src_volume(mo->volumes[closest_hit_mesh_id]);
            m_polygon_view_projection = camera.get_projection_matrix().matrix() * camera.get_view_matrix().matrix();
            m_polygon_viewport = camera.get_viewport();
            m_polygon_instance_idx = instance_idx;
            m_polygon_instance_transform = mi->get_matrix();
            m_polygon_points.push_back(mouse_position);
            m_parent.set_as_dirty();
            return true;
        }

        if (brush_mode) {
            if (action == SLAGizmoEventType::LeftDown) {
                m_brush_stroke_points.clear();
                m_brush_stroke_active = true;
                if (!m_src.mv || m_src.volume_idx != closest_hit_mesh_id) {
                    m_src.trafo = mo->volumes[closest_hit_mesh_id]->get_matrix();
                    m_src.volume_idx = closest_hit_mesh_id;
                    set_src_volume(mo->volumes[closest_hit_mesh_id]);
                }
            }
            // Cutting all parts, the stroke may run from one part onto the next.
            if (!m_brush_stroke_active || !m_src.mv || (closest_hit_mesh_id != m_src.volume_idx && !cuts_all_parts()))
                return true;

            const Vec3d world_hit = trafo_matrices[closest_hit_mesh_id] * closest_hit.cast<double>();
            const Vec3d object_hit = mi->get_matrix().inverse() * world_hit;
            if (m_brush_stroke_points.empty() || (m_brush_stroke_points.back() - object_hit).norm() >= std::max(0.5, m_brush_radius * 0.3))
                m_brush_stroke_points.emplace_back(object_hit);
            m_parent.set_as_dirty();
            return true;
        }

        if (get_selecting_state() == MeshBooleanSelectingState::SelectTool) {
            select_cutter(closest_hit_mesh_id);
            return true;
        }
        if (get_selecting_state() == MeshBooleanSelectingState::SelectSource) {
            m_src.trafo = mo->volumes[closest_hit_mesh_id]->get_matrix();
            m_src.volume_idx = closest_hit_mesh_id;
            set_src_volume(mo->volumes[closest_hit_mesh_id]);
            m_selecting_state = MeshBooleanSelectingState::SelectTool;
            return true;
        }
    }
    return true;
}

bool GLGizmoMeshBoolean::on_mouse(const wxMouseEvent &mouse_event)
{
    // wxCoord == int --> wx/types.h
    Vec2i32 mouse_coord(mouse_event.GetX(), mouse_event.GetY());
    Vec2d mouse_pos = mouse_coord.cast<double>();

    // when control is down we allow scene pan and rotation even when clicking
    // over some object
    bool control_down           = mouse_event.CmdDown();
    bool grabber_contains_mouse = (get_hover_id() != -1);
    const bool brush_mode = m_state == On && m_operation_mode == MeshBooleanOperation::Difference && m_settings.cutter_kind == CutterKind::Brush;
    const bool polygon_mode = m_state == On && m_operation_mode == MeshBooleanOperation::Difference && m_settings.cutter_kind == CutterKind::Polygon;
    if (polygon_mode && m_polygon_press_active) {
        if (mouse_event.Dragging() && mouse_event.LeftIsDown()) {
            // Mouse jitter during a click must not move the camera: any view change
            // clears the outline, so long outlines rarely survived past a few corners.
            if ((mouse_pos - m_polygon_press_position).squaredNorm() <= 64.0)
                return true;
            // A real drag from the first corner is a camera rotation, as before the
            // outline was started. Later corners stay put rather than lose the outline.
            if (m_polygon_points.size() == 1) {
                m_polygon_press_active = false;
                m_polygon_points.clear();
                m_parent.set_as_dirty();
                return false;
            }
            return true;
        }
        if (mouse_event.LeftUp()) {
            m_polygon_press_active = false;
            return true;
        }
        if (!mouse_event.LeftIsDown())
            m_polygon_press_active = false;
    }
    if (m_settings.cutter_kind == CutterKind::Polygon && !m_polygon_points.empty()) {
        if (mouse_event.RightDown() && !control_down) {
            m_polygon_points.clear();
            m_parent.set_as_dirty();
            return true;
        }
        if (mouse_event.LeftDClick() && !control_down) {
            // The first click of the double-click already placed this corner.
            // Only add one if the pointer moved well away from it, otherwise
            // the jitter between the two clicks leaves a sliver edge.
            m_polygon_press_active = false;
            if ((mouse_pos - m_polygon_points.back()).squaredNorm() > 100.0)
                gizmo_event(SLAGizmoEventType::LeftDown, mouse_pos, false, false, false);
            finish_polygon(true);
            return true;
        }
        if (mouse_event.Moving())
            m_parent.set_as_dirty();
    }
    if (brush_mode && mouse_event.Moving()) {
        m_parent.set_as_dirty();
        return false;
    }
    if (brush_mode && mouse_event.Dragging() && mouse_event.LeftIsDown()) {
        if (!control_down && gizmo_event(SLAGizmoEventType::Dragging, mouse_pos, mouse_event.ShiftDown(), mouse_event.AltDown(), false))
            return true;
    }
    if (brush_mode && mouse_event.LeftUp() && m_brush_stroke_active) {
        gizmo_event(SLAGizmoEventType::LeftUp, mouse_pos, mouse_event.ShiftDown(), mouse_event.AltDown(), control_down);
        return true;
    }
    if (mouse_event.LeftDown()) {
        const size_t corners = m_polygon_points.size();
        if ((!control_down || grabber_contains_mouse) &&
            gizmo_event(SLAGizmoEventType::LeftDown, mouse_pos, mouse_event.ShiftDown(), mouse_event.AltDown(), false)) {
            // the gizmo got the event and took some action, there is no need
            // to do anything more
            if (polygon_mode && !m_polygon_points.empty() && m_polygon_points.size() >= corners) {
                m_polygon_press_active = true;
                m_polygon_press_position = mouse_pos;
            }
            return true;
        }
    }

    return false;
}

bool GLGizmoMeshBoolean::on_init()
{
    m_shortcut_key = WXK_CONTROL_B;
    return true;
}

std::string GLGizmoMeshBoolean::on_get_name() const
{
    return _u8L("Advanced Cut");
}

bool GLGizmoMeshBoolean::on_is_activable() const
{
    return m_parent.get_selection().is_single_full_instance();
}

void GLGizmoMeshBoolean::on_render()
{
    update_busy_cursor();
    if (m_parent.get_selection().get_object_idx() < 0) {
        return;
    }
    static ModelObject* last_mo = nullptr;
    ModelObject* curr_mo = m_parent.get_selection().get_model()->objects[m_parent.get_selection().get_object_idx()];
    if (last_mo != curr_mo) {
        last_mo = curr_mo;
        m_polygon_points.clear();
        clear_preview();
        m_src.reset();
        m_tool.reset();
        m_operation_mode = MeshBooleanOperation::Difference;
        m_selecting_state = MeshBooleanSelectingState::SelectSource;
        m_parent.request_extra_frame();
        return;
    }
    BoundingBoxf3 src_bb;
    BoundingBoxf3 tool_bb;
    const ModelObject* mo = m_c->selection_info()->model_object();
    if (!mo)
        return;
    const auto refresh_volume_index = [this, mo](VolumeInfo& volume) {
        if (!volume.mv)
            return;
        const auto it = std::find(mo->volumes.begin(), mo->volumes.end(), volume.mv);
        if (it == mo->volumes.end()) {
            volume.reset();
            clear_preview();
        } else {
            volume.volume_idx = int(it - mo->volumes.begin());
        }
    };
    refresh_volume_index(m_src);
    refresh_volume_index(m_tool);
    const bool applied = poll_preview_work();
    update_busy_cursor();
    if (applied)
        return;
    const int instance_idx = m_parent.get_selection().get_instance_idx();
    if (instance_idx < 0 || size_t(instance_idx) >= mo->instances.size())
        return;
    if (m_menu_cut && !m_menu_cut->started)
        start_menu_cut();
    const Selection& selection = m_parent.get_selection();
    const Selection::IndicesList& idxs = selection.get_volume_idxs();
    std::vector<int> target_idxs;
    for (const ModelVolume* target : target_volumes())
        target_idxs.push_back(int(std::find(mo->volumes.begin(), mo->volumes.end(), target) - mo->volumes.begin()));
    for (unsigned int i : idxs) {
        const GLVolume* volume = selection.get_volume(i);
        if (std::find(target_idxs.begin(), target_idxs.end(), volume->volume_idx()) != target_idxs.end())
            src_bb.merge(volume->transformed_convex_hull_bounding_box());
        if (volume->volume_idx() == m_tool.volume_idx) {
            tool_bb = volume->transformed_convex_hull_bounding_box();
        }
    }

    ColorRGB src_color = { 1.0f, 1.0f, 1.0f };
    ColorRGB tool_color = {0.0f, 150.0f / 255.0f, 136.0f / 255.0f};
    m_parent.get_selection().render_bounding_box(src_bb, src_color, m_parent.get_scale());
    m_parent.get_selection().render_bounding_box(tool_bb, tool_color, m_parent.get_scale());

    if (m_preview && !preview_is_current())
        clear_preview();
    if (m_preview)
        render_preview();
    if (m_operation_mode == MeshBooleanOperation::Difference && m_settings.cutter_kind == CutterKind::Brush)
        render_brush_cursor();
}

void GLGizmoMeshBoolean::on_set_state()
{
    if (m_state == EState::On) {
        clear_preview();
        m_polygon_points.clear();
        m_brush_stroke_active = false;
        m_brush_stroke_points.clear();
        m_src.reset();
        m_tool.reset();
        m_diff_delete_input = false;
        m_inter_delete_input = false;
        m_operation_mode = MeshBooleanOperation::Difference;
        m_selecting_state = MeshBooleanSelectingState::SelectSource;
    }
    else if (m_state == EState::Off) {
        clear_preview();
        m_polygon_points.clear();
        m_brush_stroke_active = false;
        m_brush_stroke_points.clear();
        m_src.reset();
        m_tool.reset();
        m_diff_delete_input = false;
        m_inter_delete_input = false;
        m_operation_mode = MeshBooleanOperation::Undef;
        m_selecting_state = MeshBooleanSelectingState::Undef;
        if (m_menu_cut) {
            m_settings = m_menu_cut->saved_settings;
            m_menu_cut.reset();
        }
        close_warning();
        update_busy_cursor();
    }
}

void GLGizmoMeshBoolean::update_busy_cursor()
{
    const bool busy = m_state == EState::On && m_preview_work != nullptr;
    if (busy == m_busy_cursor)
        return;
    m_busy_cursor = busy;
    m_parent.set_cursor(busy ? GLCanvas3D::Wait : GLCanvas3D::Standard);
}

CommonGizmosDataID GLGizmoMeshBoolean::on_get_requirements() const
{
    return CommonGizmosDataID(
        int(CommonGizmosDataID::SelectionInfo)
        | int(CommonGizmosDataID::InstancesHider)
        | int(CommonGizmosDataID::Raycaster)
        | int(CommonGizmosDataID::ObjectClipper));
}

void GLGizmoMeshBoolean::on_render_input_window(float x, float y, float bottom_limit)
{
    y = std::min(y, bottom_limit - ImGui::GetWindowHeight());

    static float last_y = 0.0f;
    static float last_w = 0.0f;

    const float currt_scale = m_parent.get_scale();
    ImGuiWrapper::push_toolbar_style(currt_scale);
    GizmoImguiSetNextWIndowPos(x, y, ImGuiCond_Always, 0.0f, 0.0f);
    GizmoImguiBegin("MeshBoolean", ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar);
    const int max_cap_length = ImGui::GetStyle().WindowPadding.x + ImGui::GetStyle().ItemSpacing.x +
                               ImGui::CalcTextSize(_u8L("Cut from").c_str()).x;

    const int select_btn_length = 2 * ImGui::GetStyle().FramePadding.x + std::max(ImGui::CalcTextSize(("1 " + _u8L("selected")).c_str()).x, ImGui::CalcTextSize(_u8L("Select").c_str()).x);

    auto selectable = [this](const std::string& label, bool selected, const ImVec2& size_arg) {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, { 0,0 });

        ImGuiWindow* window = ImGui::GetCurrentWindow();
        const ImVec2 label_size = ImGui::CalcTextSize(label.c_str(), NULL, true);
        ImVec2 pos = window->DC.CursorPos;
        ImVec2 size = ImGui::CalcItemSize(size_arg, label_size.x + ImGui::GetStyle().FramePadding.x * 2.0f, label_size.y + ImGui::GetStyle().FramePadding.y * 2.0f);
        bool hovered = ImGui::IsMouseHoveringRect(pos, pos + size);

        if (selected || hovered) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, 1.f, 1.f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Button, { 0, 150.0f / 255.0f, 136.0f / 255.0f, 1.0f });
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, { 0, 150.0f / 255.0f, 136.0f / 255.0f, 1.0f });
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, { 0, 150.0f / 255.0f, 136.0f / 255.0f, 1.0f });
        }
        else {
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, { 0, 150.0f / 255.0f, 136.0f / 255.0f, 1.0f });
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, { 0, 150.0f / 255.0f, 136.0f / 255.0f, 1.0f });
        }

        bool res = ImGui::Button(label.c_str(), size_arg);

        if (selected || hovered) {
            ImGui::PopStyleColor(4);
        }
        else {
            ImGui::PopStyleColor(2);
        }

        ImGui::PopStyleVar(1);
        return res;
    };

    auto operate_button = [this](const wxString &label, bool enable) {
        if (!enable) {
            ImGui::PushItemFlag(ImGuiItemFlags_Disabled, true);
            if (m_is_dark_mode) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(39.0f / 255.0f, 39.0f / 255.0f, 39.0f / 255.0f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(108.0f / 255.0f, 108.0f / 255.0f, 108.0f / 255.0f, 1.0f));
            }
            else {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(230.0f / 255.0f, 230.0f / 255.0f, 230.0f / 255.0f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(163.0f / 255.0f, 163.0f / 255.0f, 163.0f / 255.0f, 1.0f));
            }
        }

        bool res = m_imgui->button(label.c_str());

        if (!enable) {
            ImGui::PopItemFlag();
            ImGui::PopStyleColor(2);
        }
        return res;
    };

    {
        const std::pair<CutterKind, std::string> cutters[] = {
            { CutterKind::Shape, _u8L("Shape") },
            { CutterKind::Brush, _u8L("Brush") },
            { CutterKind::Polygon, _u8L("Polygon") },
        };
        ImGui::AlignTextToFramePadding();
        m_imgui->text(_L("Cut with"));
        for (const auto& [kind, label] : cutters) {
            ImGui::SameLine();
            if (selectable(label, m_settings.cutter_kind == kind, ImVec2(0, 0)) && m_settings.cutter_kind != kind) {
                m_settings.cutter_kind = kind;
                m_polygon_points.clear();
                m_brush_stroke_active = false;
                m_brush_stroke_points.clear();
                m_selecting_state = MeshBooleanSelectingState::SelectSource;
                ++m_cutter_revision;
                clear_preview();
            }
        }
    }

    const bool all_parts = cuts_all_parts();
    if (all_parts && m_settings.cutter_kind == CutterKind::Shape) {
        m_selecting_state = MeshBooleanSelectingState::SelectTool;
        ensure_source_volume();
    }
    if (!all_parts) {
        ImGui::AlignTextToFramePadding();
        m_imgui->text(_L("Cut from"));
        ImGui::SameLine(max_cap_length);
    }
    std::string select_src_str = m_src.mv ? "1 " + _u8L("selected") :
        (m_settings.cutter_kind == CutterKind::Brush ? _u8L("Auto on stroke") : _u8L("Select"));
    select_src_str += "##select_source_volume";
    if (!all_parts) {
        ImGui::PushItemWidth(select_btn_length);
        if (selectable(select_src_str, m_selecting_state == MeshBooleanSelectingState::SelectSource, ImVec2(select_btn_length, 0)))
            m_selecting_state = MeshBooleanSelectingState::SelectSource;
        ImGui::PopItemWidth();
    }
    if (m_src.mv && !all_parts) {
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        m_imgui->text(m_src.mv->name);

        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Button, { 0, 0, 0, 0 });
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGui::GetStyleColorVec4(ImGuiCol_Button));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::GetStyleColorVec4(ImGuiCol_Button));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::GetStyleColorVec4(ImGuiCol_Button));
        ImGui::PushStyleColor(ImGuiCol_Border, { 0, 0, 0, 0 });
        if (ImGui::Button((into_u8(ImGui::TextSearchCloseIcon) + "##src").c_str(), {18, 18}))
        {
            clear_preview();
            m_src.reset();
            m_polygon_points.clear();
        }
        ImGui::PopStyleColor(5);
    }

    if (m_settings.cutter_kind == CutterKind::Shape) {
        render_shape_input();
    } else if (m_settings.cutter_kind == CutterKind::Polygon) {
        m_imgui->text(_L("Click corners around the area to cut through. You can start outside the model."));
        m_imgui->text(_L("Double-click the last corner to apply. Esc or right-click clears the outline."));
        m_imgui->text(_L("Set up the view first: zooming, panning or rotating clears the outline."));
        if (!m_polygon_points.empty())
            m_imgui->text(wxString::Format(_L("Corners: %d"), int(m_polygon_points.size())));
        if (!m_polygon_points.empty()) {
            const Camera& camera = wxGetApp().plater()->get_camera();
            if (m_polygon_viewport != camera.get_viewport() ||
                !m_polygon_view_projection.isApprox(camera.get_projection_matrix().matrix() * camera.get_view_matrix().matrix())) {
                m_polygon_points.clear();
            } else {
                ImDrawList* draw = ImGui::GetForegroundDrawList();
                const auto screen_point = [](const Vec2d& p) { return ImVec2(float(p.x()), float(p.y())); };
                const ImU32 color = IM_COL32(255, 255, 255, 255);
                for (size_t i = 0; i < m_polygon_points.size(); ++i) {
                    draw->AddCircleFilled(screen_point(m_polygon_points[i]), 3.f, color);
                    if (i > 0)
                        draw->AddLine(screen_point(m_polygon_points[i - 1]), screen_point(m_polygon_points[i]), color, 2.f);
                }
                const auto mouse = screen_point(m_parent.get_local_mouse_position());
                draw->AddLine(screen_point(m_polygon_points.back()), mouse, color, 2.f);
                if (m_polygon_points.size() >= 2)
                    draw->AddLine(mouse, screen_point(m_polygon_points.front()), color, 1.f);
            }
        }
    } else if (m_settings.cutter_kind == CutterKind::Brush) {
        const double min_radius = 0.25;
        const double max_radius = 100.0;
        ImGui::SetNextItemWidth(m_imgui->scaled(12.0f));
        if (ImGui::DragScalar(_u8L("Brush radius (mm)").c_str(), ImGuiDataType_Double, &m_brush_radius,
                              0.1f, &min_radius, &max_radius, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
            m_brush_radius = std::clamp(m_brush_radius, min_radius, max_radius);
            ++m_cutter_revision;
            clear_preview();
        }
        if (!all_parts)
            m_imgui->text(_L("The first stroke selects the part under the brush."));
        m_imgui->text(_L("Click and drag over the model to paint the area to cut."));
        m_imgui->text(_L("Release the mouse to preview the cut."));
    }

    if (m_operation_mode == MeshBooleanOperation::Difference) {
        int filament_count = 1;
        if (wxGetApp().preset_bundle) {
            const ConfigOptionStrings* filament_colours = wxGetApp().preset_bundle->project_config.option<ConfigOptionStrings>("filament_colour");
            if (filament_colours)
                filament_count = std::max(1, int(filament_colours->values.size()));
        }
        m_settings.new_face_filament = std::min(m_settings.new_face_filament, filament_count);
        const std::string preview_label = m_settings.new_face_filament == 0 ? _u8L("Part default") :
            _u8L("Filament") + " " + std::to_string(m_settings.new_face_filament);
        if (ImGui::BeginCombo(_u8L("Cavity wall filament").c_str(), preview_label.c_str())) {
            if (ImGui::Selectable(_u8L("Part default").c_str(), m_settings.new_face_filament == 0)) {
                clear_preview();
                m_settings.new_face_filament = 0;
            }
            for (int filament = 1; filament <= filament_count; ++filament) {
                const std::string label = _u8L("Filament") + " " + std::to_string(filament);
                if (ImGui::Selectable(label.c_str(), m_settings.new_face_filament == filament)) {
                    clear_preview();
                    m_settings.new_face_filament = filament;
                }
            }
            ImGui::EndCombo();
        }

        if (const ModelObject* object = selected_object(); object && count_model_parts(*object) > 1) {
            const bool cut_all_before = m_settings.cut_all_parts;
            m_imgui->bbl_checkbox(_L("Cut all parts of the object"), m_settings.cut_all_parts);
            if (cut_all_before != m_settings.cut_all_parts) {
                clear_preview();
                m_polygon_points.clear();
                m_src.reset();
                m_selecting_state = MeshBooleanSelectingState::SelectSource;
            }
        }

        const std::pair<RemovedPiece, std::string> removed_choices[] = {
            { RemovedPiece::Parts, _u8L("Keep as parts of this object") },
            { RemovedPiece::Object, _u8L("Keep as its own object") },
            { RemovedPiece::Delete, _u8L("Delete") },
        };
        if (ImGui::BeginCombo(_u8L("Removed piece").c_str(), removed_choices[static_cast<int>(m_settings.removed_piece)].second.c_str())) {
            for (const auto& [choice, label] : removed_choices) {
                if (ImGui::Selectable(label.c_str(), m_settings.removed_piece == choice) && m_settings.removed_piece != choice) {
                    clear_preview();
                    m_settings.removed_piece = choice;
                }
            }
            ImGui::EndCombo();
        }
    }

    if (const ModelObject* object = selected_object(); object && object->instances.size() > 1)
        m_imgui->text(_L("The cut applies to every instance of this object."));

    if (m_preview_work) {
        m_imgui->text(m_preview_work->apply_on_completion ? _L("Cutting…") : _L("Preparing the preview…"));
        if (operate_button(_L("Cancel") + "##cancel_boolean_work", true))
            cancel_preview_work();
    } else if (m_preview) {
        m_imgui->text(_L("This is a preview. The model changes when you apply it."));
        if (m_preview->empty()) {
            if (operate_button(_L("Remove whole part") + "##apply_empty", true))
                apply_preview();
        } else if (operate_button(_L("Apply") + "##apply_boolean", true)) {
            apply_preview();
        }
        ImGui::SameLine();
        if (operate_button(_L("Cancel") + "##cancel_boolean", true))
            clear_preview();
    } else if (m_settings.cutter_kind == CutterKind::Polygon) {
        const bool ready = m_polygon_points.size() >= 3;
        if (operate_button(_L("Cut") + "##cut_polygon", ready))
            finish_polygon(true);
        ImGui::SameLine();
        if (operate_button(_L("Preview") + "##preview_polygon", ready))
            finish_polygon(false);
    } else if (m_settings.cutter_kind == CutterKind::Shape) {
        const bool ready = m_src.mv && m_tool.mv;
        if (operate_button(_L("Cut") + "##cut_shape", ready))
            cut_with_shape(true);
        ImGui::SameLine();
        if (operate_button(_L("Preview") + "##preview_shape", ready))
            cut_with_shape(false);
    }

    float win_w = ImGui::GetWindowWidth();
    if (last_w != win_w || last_y != y) {
        // ask canvas for another frame to render the window in the correct position
        m_imgui->set_requires_extra_frame();
        m_parent.set_as_dirty();
        m_parent.request_extra_frame();
        if (last_w != win_w)
            last_w = win_w;
        if (last_y != y)
            last_y = y;
    }

    GizmoImguiEnd();
    ImGuiWrapper::pop_toolbar_style();
}

void GLGizmoMeshBoolean::render_shape_input()
{
    const ModelObject* object = selected_object();
    if (!object)
        return;

    // One negative part is the usual case; no need to ask for it.
    if (!m_tool.mv && !m_preview && !m_preview_work) {
        const auto last = std::find_if(object->volumes.rbegin(), object->volumes.rend(),
            [](const ModelVolume* volume) { return volume->is_negative_volume(); });
        if (last != object->volumes.rend())
            select_cutter(int(object->volumes.rend() - last) - 1);
    }

    // Any part can cut, but not the only solid one: nothing would be left to cut.
    const bool single_part = count_model_parts(*object) == 1;
    std::vector<int> candidates;
    for (size_t i = 0; i < object->volumes.size(); ++i)
        if (!object->volumes[i]->is_model_part() || !single_part)
            candidates.push_back(int(i));
    if (!candidates.empty()) {
        const std::string current = m_tool.mv ? m_tool.mv->name : _u8L("Select");
        if (ImGui::BeginCombo(_u8L("Cutting shape").c_str(), current.c_str())) {
            for (int idx : candidates) {
                const ModelVolume* volume = object->volumes[idx];
                const std::string label = volume->name + "##cutter" + std::to_string(idx);
                if (ImGui::Selectable(label.c_str(), volume == m_tool.mv) && volume != m_tool.mv)
                    select_cutter(idx);
            }
            ImGui::EndCombo();
        }
    }

    ImGui::AlignTextToFramePadding();
    m_imgui->text(_L("Add shape"));
    for (const char* shape : { L("Cube"), L("Cylinder"), L("Sphere"), L("Cone"), L("Torus") }) {
        ImGui::SameLine();
        if (m_imgui->button(_(shape) + "##add_shape"))
            add_shape(shape);
    }
    m_imgui->text(_L("The shape is added as a negative part. Move, rotate and scale it into place,"));
    m_imgui->text(_L("then right-click it and choose \"Cut out of model\"."));

    if (m_tool.mv && m_tool.mv->is_model_part()) {
        const bool delete_before = m_diff_delete_input;
        m_imgui->bbl_checkbox(_L("Delete the cutting shape afterwards"), m_diff_delete_input);
        if (delete_before != m_diff_delete_input)
            clear_preview();
    }
}

bool GLGizmoMeshBoolean::create_preview(const std::string& operation, bool delete_input, bool apply_on_completion)
{
    clear_preview();
    const bool drawn_cutter = m_operation_mode == MeshBooleanOperation::Difference && m_settings.cutter_kind != CutterKind::Shape;
    if (!m_src.mv || (!drawn_cutter && (!m_tool.mv || m_src.mv == m_tool.mv)))
        return false;

    const Selection& selection = m_parent.get_selection();
    ModelObject* object = m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    const int instance_idx = selection.get_instance_idx();
    if (!object || instance_idx < 0 || size_t(instance_idx) >= object->instances.size() ||
        std::find(object->volumes.begin(), object->volumes.end(), m_src.mv) == object->volumes.end() ||
        (!drawn_cutter && std::find(object->volumes.begin(), object->volumes.end(), m_tool.mv) == object->volumes.end()))
        return false;

    std::vector<TriangleMesh> tool_meshes;
    if (drawn_cutter && m_settings.cutter_kind == CutterKind::Brush) {
        tool_meshes = make_brush_cutter_meshes();
    } else {
        TriangleMesh tool_mesh = drawn_cutter ? make_polygon_cutter_mesh() : m_tool.mv->mesh();
        if (!tool_mesh.empty())
            tool_meshes.push_back(std::move(tool_mesh));
    }
    if (tool_meshes.empty()) {
        if (drawn_cutter && m_settings.cutter_kind == CutterKind::Polygon)
            show_warning(_u8L("Draw a polygon with at least three corners and no crossing edges."));
        return false;
    }
    if (!drawn_cutter)
        tool_meshes.front().transform(m_tool.trafo, true);

    Preview preview;
    preview.operation = m_operation_mode;
    preview.object_id = object->id();
    preview.cutter_instance_idx = instance_idx;
    preview.cutter_instance_transform = object->instances[instance_idx]->get_matrix();
    preview.drawn_cutter = drawn_cutter;
    preview.cutter_revision = m_cutter_revision;
    if (!drawn_cutter)
        preview.tool_id = m_tool.mv->id();
    preview.tool_mesh = drawn_cutter ? nullptr : m_tool.mv->mesh_ptr().get();
    preview.tool_transform = drawn_cutter ? Transform3d::Identity() : m_tool.trafo;
    preview.delete_input = delete_input;
    const bool difference = m_operation_mode == MeshBooleanOperation::Difference && operation == "A_NOT_B";
    preview.removed_piece = difference ? m_settings.removed_piece : RemovedPiece::Delete;

    BoundingBoxf3 tool_bounds;
    for (const TriangleMesh& tool : tool_meshes)
        tool_bounds.merge(tool.bounding_box());

    auto work = std::make_shared<PreviewWork>();
    for (const ModelVolume* volume : target_volumes()) {
        const Transform3d trafo = volume->get_matrix();
        if (volume->mesh().empty() || (difference && !volume->mesh().transformed_bounding_box(trafo).intersects(tool_bounds)))
            continue;
        PreviewPart part;
        part.id = volume->id();
        part.source_mesh = volume->mesh_ptr().get();
        part.config_timestamp = static_cast<const ObjectBase&>(volume->config).timestamp();
        part.mmu_timestamp = volume->mmu_segmentation_facets.timestamp();
        part.support_timestamp = volume->supported_facets.timestamp();
        part.seam_timestamp = volume->seam_facets.timestamp();
        part.fuzzy_timestamp = volume->fuzzy_skin_facets.timestamp();
        part.transform = trafo;
        preview.parts.push_back(std::move(part));

        PartInput input;
        // Boolean inputs and the generated result use model-object coordinates.
        input.mesh = volume->mesh();
        input.mesh.transform(trafo, true);
        input.name = volume->name;
        input.filament = std::max(1, volume->extruder_id());
        if (volume->is_any_painted() && volume->is_model_part()) {
            input.paint_mesh = volume->mesh_ptr();
            input.painting.emplace();
            input.painting->supported = volume->supported_facets.get_data();
            input.painting->seam = volume->seam_facets.get_data();
            input.painting->mmu = volume->mmu_segmentation_facets.get_data();
            input.painting->fuzzy = volume->fuzzy_skin_facets.get_data();
            input.painting->transform = trafo;
        }
        work->part_inputs.push_back(std::move(input));
    }
    if (preview.parts.empty()) {
        show_warning(_u8L("The cutter does not touch the model."));
        return false;
    }
    work->snapshot = std::move(preview);
    work->apply_on_completion = apply_on_completion;
    work->new_face_filament = m_settings.new_face_filament;
    work->tool_inputs = std::move(tool_meshes);
    work->operation = operation;
    // Shows as in progress straight away; if a cancelled worker is still running,
    // poll_preview_work() starts this one when it ends.
    m_preview_work = work;
    if (!start_preview_work(work)) {
        m_preview_work.reset();
        show_warning(warning_text);
        return false;
    }
    update_busy_cursor();
    m_parent.set_as_dirty();
    m_parent.request_extra_frame();
    return true;
}

bool GLGizmoMeshBoolean::compute_part(const PreviewWork& work, const PartInput& input, const std::vector<TriangleMesh>& tools,
                                      PreviewPart& part, std::vector<PreviewFacetData>& surfaces)
{
    using Slic3r::MeshBoolean::mcut::BooleanResult;
    using SplittingData = TriangleSelector::TriangleSplittingData;
    const bool difference = work.snapshot.operation == MeshBooleanOperation::Difference;
    const auto cancelled = [&work]() { return work.cancelled.load(std::memory_order_acquire); };
    const auto valid = [](const BooleanResult& result) {
        return result.source_faces.size() == result.mesh.its.indices.size() &&
               result.source_face_ids.size() == result.mesh.its.indices.size();
    };

    // Moves the part's paint onto a result mesh. add_volume() centers that mesh, so the paint
    // has to match the centered one.
    TriangleSelector::SavedPainting painting;
    if (input.painting && input.paint_mesh) {
        painting = *input.painting;
        painting.mesh = *input.paint_mesh;
    }
    const auto remap_all = [&](const BooleanResult& result, const TriangleMesh& centered, const Vec3d& center, PreviewAnnotations& out) {
        const Transform3d target_transform = Geometry::translation_transform(center);
        const auto remap = [&](const SplittingData& source, SplittingData& target) {
            if (!source.bitstream.empty() && !cancelled())
                target = TriangleSelector::remap_painting(painting.mesh.its, source, centered.its, target_transform, std::nullopt,
                                                          painting.transform, &result.source_faces, &result.source_face_ids);
        };
        remap(painting.supported, out.supported);
        remap(painting.seam, out.seam);
        remap(painting.mmu, out.mmu);
        remap(painting.fuzzy, out.fuzzy);
    };
    const auto centered_copy = [](const TriangleMesh& mesh, const Vec3d& center) {
        TriangleMesh centered = mesh;
        centered.transform(Geometry::translation_transform(-center), true);
        return centered;
    };

    BooleanResult result;
    const bool success = tools.size() == 1 ?
        Slic3r::MeshBoolean::mcut::make_boolean(input.mesh, tools.front(), result, work.operation) :
        work.operation == "A_NOT_B" && subtract_brush_cutters(input.mesh, tools, result);
    if (!success || !valid(result) || cancelled())
        return false;
    if (difference && difference_left_source_unchanged(input.mesh, result)) {
        part.unchanged = true;
        return true;
    }
    if (result.mesh.empty()) {
        part.inside_cutter = part.unchanged = work.snapshot.removed_piece == RemovedPiece::Parts;
        return true;
    }

    const auto add_surfaces = [&](const TriangleSelector& selector, const SplittingData& mmu, bool removed) {
        std::vector<EnforcerBlockerType> states = TriangleSelector::extract_used_facet_states(mmu);
        states.push_back(EnforcerBlockerType::NONE);
        std::sort(states.begin(), states.end(), [](EnforcerBlockerType lhs, EnforcerBlockerType rhs) {
            return static_cast<int>(lhs) < static_cast<int>(rhs);
        });
        states.erase(std::unique(states.begin(), states.end()), states.end());
        for (EnforcerBlockerType state : states) {
            indexed_triangle_set facets = selector.get_facets(state);
            if (facets.indices.empty())
                continue;
            const int filament = state == EnforcerBlockerType::NONE ? input.filament : static_cast<int>(state);
            surfaces.push_back({ std::move(facets), std::max(1, filament), removed });
        }
    };

    // A failure here fails the whole cut, so material the user asked to keep is never lost silently.
    if (work.snapshot.removed_piece != RemovedPiece::Delete) {
        BooleanResult removed;
        if (!intersect_brush_cutters(input.mesh, tools, removed) || !valid(removed) || cancelled())
            return false;
        if (!removed.mesh.empty()) {
            const Vec3d center = removed.mesh.bounding_box().center();
            const TriangleMesh removed_display = centered_copy(removed.mesh, center);
            remap_all(removed, removed_display, center, part.removed_annotations);
            // The piece stays in the object, so the preview shows it too.
            if (!work.apply_on_completion && work.snapshot.removed_piece == RemovedPiece::Parts) {
                TriangleSelector removed_selector(removed_display);
                if (!part.removed_annotations.mmu.bitstream.empty())
                    removed_selector.deserialize(part.removed_annotations.mmu);
                add_surfaces(removed_selector, part.removed_annotations.mmu, true);
            }
            part.removed_mesh = std::move(removed.mesh);
        }
    }

    const Vec3d center = result.mesh.bounding_box().center();
    const TriangleMesh display_mesh = centered_copy(result.mesh, center);
    remap_all(result, display_mesh, center, part.annotations);
    if (cancelled())
        return false;

    TriangleSelector selector(display_mesh);
    if (!part.annotations.mmu.bitstream.empty())
        selector.deserialize(part.annotations.mmu);
    if (difference && work.new_face_filament > 0) {
        const EnforcerBlockerType state = static_cast<EnforcerBlockerType>(work.new_face_filament);
        for (size_t face = 0; face < result.source_faces.size(); ++face)
            if (!result.source_faces[face])
                selector.set_facet(static_cast<int>(face), state);
        part.annotations.mmu = selector.serialize();
    }

    if (!work.apply_on_completion)
        add_surfaces(selector, part.annotations.mmu, false);
    // Keep raw output geometry for Apply. The remapped annotations are stored
    // alongside it so the committed labels exactly match this preview.
    part.mesh = std::move(result.mesh);
    return true;
}

bool GLGizmoMeshBoolean::start_preview_work(const std::shared_ptr<PreviewWork>& work)
{
    if (work->started)
        return true;
    bool expected_inactive = false;
    if (!boolean_preview_worker_active.compare_exchange_strong(expected_inactive, true, std::memory_order_acq_rel))
        return true;
    work->started = true;
    try {
        std::thread([work, inputs = std::move(work->part_inputs), tools = std::move(work->tool_inputs)]() mutable {
            struct WorkerActiveReset {
                ~WorkerActiveReset() { boolean_preview_worker_active.store(false, std::memory_order_release); }
            } reset_active;
            std::vector<PreviewPart> results(inputs.size());
            std::vector<std::vector<PreviewFacetData>> surfaces(inputs.size());
            bool success = true;
            std::string failed_part;
            for (size_t i = 0; i < inputs.size() && success; ++i) {
                try {
                    success = !work->cancelled.load(std::memory_order_acquire) &&
                              compute_part(*work, inputs[i], tools, results[i], surfaces[i]);
                } catch (...) {
                    success = false;
                }
                if (!success)
                    failed_part = inputs[i].name;
                inputs[i] = PartInput{};
            }
            std::lock_guard<std::mutex> lock(work->mutex);
            work->success = success;
            work->failed_part = std::move(failed_part);
            work->results = std::move(results);
            work->surfaces = std::move(surfaces);
            work->done = true;
        }).detach();
    } catch (...) {
        boolean_preview_worker_active.store(false, std::memory_order_release);
        return false;
    }
    return true;
}

bool GLGizmoMeshBoolean::poll_preview_work()
{
    std::shared_ptr<PreviewWork> work = m_preview_work;
    if (!work)
        return false;

    if (!work->started) {
        if (!start_preview_work(work)) {
            m_preview_work.reset();
            show_warning(warning_text);
            m_parent.set_as_dirty();
            return false;
        }
        m_parent.request_extra_frame();
        return false;
    }

    bool done = false;
    {
        std::lock_guard<std::mutex> lock(work->mutex);
        done = work->done;
    }
    if (!done) {
        m_parent.request_extra_frame();
        return false;
    }
    m_preview_work.reset();
    if (work->cancelled.load(std::memory_order_acquire))
        return false;
    const auto redraw = [this]() {
        m_parent.set_as_dirty();
        m_parent.request_extra_frame();
    };
    if (!work->success || work->results.size() != work->snapshot.parts.size()) {
        show_warning(work->failed_part.empty() ? warning_text : warning_text + ": " + work->failed_part);
        redraw();
        return false;
    }

    m_preview = std::move(work->snapshot);
    if (!preview_is_current()) {
        m_preview.reset();
        redraw();
        return false;
    }

    Preview preview = std::move(*m_preview);
    m_preview.reset();
    for (size_t i = 0; i < preview.parts.size(); ++i) {
        PreviewPart& part = preview.parts[i];
        PreviewPart& result = work->results[i];
        part.unchanged = result.unchanged;
        part.inside_cutter = result.inside_cutter;
        part.mesh = std::move(result.mesh);
        part.annotations = std::move(result.annotations);
        part.removed_mesh = std::move(result.removed_mesh);
        part.removed_annotations = std::move(result.removed_annotations);
    }
    if (std::all_of(preview.parts.begin(), preview.parts.end(), [](const PreviewPart& part) { return part.unchanged; })) {
        const bool any_inside = std::any_of(preview.parts.begin(), preview.parts.end(),
            [](const PreviewPart& part) { return part.inside_cutter; });
        show_warning(any_inside ? _u8L("The cut only takes whole parts, which are already separate parts of this object.") :
                                  _u8L("The cutter does not touch the model."));
        redraw();
        return false;
    }
    close_warning();
    if (work->apply_on_completion) {
        m_preview = std::move(preview);
        apply_preview();
        return true;
    }
    finish_preview(std::move(preview), std::move(work->surfaces));
    return false;
}

void GLGizmoMeshBoolean::cancel_preview_work()
{
    if (!m_preview_work)
        return;
    m_preview_work->cancelled.store(true, std::memory_order_release);
    m_preview_work.reset();
    m_parent.set_as_dirty();
    m_parent.request_extra_frame();
}

void GLGizmoMeshBoolean::finish_preview(Preview preview, std::vector<std::vector<PreviewFacetData>> surfaces)
{
    const std::vector<std::string> filament_colours = wxGetApp().plater()->get_extruder_colors_from_plater_config();
    for (size_t i = 0; i < preview.parts.size(); ++i) {
        if (preview.parts[i].mesh.empty())
            continue;
        // Preview surfaces are built from the centered display mesh. Translate
        // them back to the raw Boolean result's object-space position when drawn.
        const Vec3d center = preview.parts[i].mesh.bounding_box().center();
        const Vec3d removed_center = preview.parts[i].removed_mesh.empty() ? Vec3d(Vec3d::Zero()) :
            preview.parts[i].removed_mesh.bounding_box().center();
        for (PreviewFacetData& surface : surfaces[i]) {
            ColorRGBA color(0.72f, 0.72f, 0.72f, 0.78f);
            if (size_t(surface.filament - 1) < filament_colours.size()) {
                unsigned char rgba[4] = { 0, 0, 0, 255 };
                if (BitmapCache::parse_color4(filament_colours[surface.filament - 1], rgba))
                    color = ColorRGBA(float(rgba[0]) / 255.f, float(rgba[1]) / 255.f, float(rgba[2]) / 255.f, 0.78f);
            }
            // Tint the cut-out piece orange so the cut can be seen while the piece stays in place.
            if (surface.removed)
                color = ColorRGBA(0.5f * color.r() + 0.5f, 0.5f * color.g() + 0.25f, 0.5f * color.b(), color.a());
            auto model = std::make_unique<GLModel>();
            model->init_from(surface.facets);
            m_preview_surfaces.push_back({ std::move(model), color, surface.removed ? removed_center : center });
        }
    }

    m_preview = std::move(preview);
    hide_preview_inputs();
    m_parent.set_as_dirty();
    m_parent.request_extra_frame();
}

void GLGizmoMeshBoolean::finish_polygon(bool apply_on_completion)
{
    if (m_polygon_points.size() < 3)
        return;
    ++m_cutter_revision;
    if (create_preview("A_NOT_B", false, apply_on_completion))
        m_polygon_points.clear();
    m_parent.set_as_dirty();
}

TriangleMesh GLGizmoMeshBoolean::make_polygon_cutter_mesh() const
{
    const Camera& camera = wxGetApp().plater()->get_camera();
    const auto& viewport = camera.get_viewport();
    const Transform3d view = camera.get_view_matrix();
    const Eigen::Matrix4d projection = camera.get_projection_matrix().matrix();
    const ModelObject* object = m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    const int instance_idx = m_parent.get_selection().get_instance_idx();
    if (!object || instance_idx != m_polygon_instance_idx || instance_idx < 0 ||
        size_t(instance_idx) >= object->instances.size() ||
        std::find(object->volumes.begin(), object->volumes.end(), m_src.mv) == object->volumes.end() ||
        !m_src.mv || viewport[2] <= 0 || viewport[3] <= 0 || viewport != m_polygon_viewport ||
        !m_polygon_view_projection.isApprox(projection * view.matrix()))
        return {};
    const Transform3d instance = object->instances[instance_idx]->get_matrix();
    if (!instance.isApprox(m_polygon_instance_transform))
        return {};

    // Use an upward screen Y axis so the front cap has outward-facing winding.
    // Drop corners within a few pixels of the previous one (double-click
    // jitter, or a final click on the first corner to close the outline).
    Polygon outline;
    for (const Vec2d& point : m_polygon_points) {
        const Point p(std::lround(point.x()), std::lround(viewport[3] - point.y()));
        if (outline.points.empty() || (p - outline.points.back()).cast<double>().squaredNorm() > 36.0)
            outline.points.push_back(p);
    }
    while (outline.points.size() > 3 &&
           (outline.points.front() - outline.points.back()).cast<double>().squaredNorm() <= 36.0)
        outline.points.pop_back();
    if (!outline.is_valid() || std::abs(outline.area()) <= 1.0)
        return {};
    outline.make_counter_clockwise();
    const Polygons simplified = outline.simplify(0.0);
    if (simplified.size() != 1 || !simplified.front().is_valid() ||
        std::abs(simplified.front().area() - outline.area()) > outline.area() * 1e-9)
        return {};
    const Polygon& contour = simplified.front();

    Triangulation::Indices cap;
    try {
        cap = Triangulation::triangulate(contour);
    } catch (const std::exception&) {
        return {};
    }
    const int count = static_cast<int>(contour.points.size());
    if (cap.size() != size_t(count - 2))
        return {};

    // Unproject the same outline at two planes enclosing every part to cut.
    // Perspective views produce a tapered cutter that follows the screen outline.
    BoundingBoxf3 bounds;
    for (const ModelVolume* volume : target_volumes())
        bounds.merge(volume->mesh().transformed_bounding_box(view * instance * volume->get_matrix()));
    if (!bounds.defined)
        return {};
    const double front = -std::max(camera.get_near_z() * 0.01, -bounds.max.z() - 1.0);
    const double back = bounds.min.z() - 1.0;
    if (front <= back)
        return {};
    const Eigen::Matrix4d unproject = m_polygon_view_projection.inverse();
    indexed_triangle_set mesh;
    mesh.vertices.reserve(2 * count);
    for (double z : { front, back }) {
        const Eigen::Vector4d clip_depth = projection * Eigen::Vector4d(0.0, 0.0, z, 1.0);
        for (const Point& point : contour.points) {
            const double x = 2.0 * (point.x() - viewport[0]) / viewport[2] - 1.0;
            const double y = 2.0 * (point.y() - viewport[1]) / viewport[3] - 1.0;
            const Eigen::Vector4d world = unproject * Eigen::Vector4d(x, y, clip_depth.z() / clip_depth.w(), 1.0);
            if (!world.allFinite() || std::abs(world.w()) <= EPSILON)
                return {};
            mesh.vertices.emplace_back((world.head<3>() / world.w()).cast<float>());
        }
    }
    mesh.indices.reserve(2 * (cap.size() + count));
    for (Vec3i32 face : cap) {
        if (cross2((contour.points[face[1]] - contour.points[face[0]]).cast<double>(),
                   (contour.points[face[2]] - contour.points[face[0]]).cast<double>()) < 0.0)
            std::swap(face[1], face[2]);
        mesh.indices.push_back(face);
        mesh.indices.emplace_back(face[0] + count, face[2] + count, face[1] + count);
    }
    for (int i = 0; i < count; ++i) {
        const int next = (i + 1) % count;
        mesh.indices.emplace_back(i, i + count, next + count);
        mesh.indices.emplace_back(i, next + count, next);
    }
    TriangleMesh cutter(std::move(mesh));
    cutter.transform(instance.inverse(), true);
    return cutter;
}

std::vector<TriangleMesh> GLGizmoMeshBoolean::make_brush_cutter_meshes() const
{
    // Smoothed, and split into pieces where the stroke crosses itself; see BrushStroke.hpp.
    return make_brush_stroke_cutters(m_brush_stroke_points, m_brush_radius);
}

void GLGizmoMeshBoolean::render_brush_cursor()
{
    const Size canvas_size = m_parent.get_canvas_size();
    const float width = float(canvas_size.get_width());
    const float height = float(canvas_size.get_height());
    if (width <= 0.0f || height <= 0.0f)
        return;

    const Vec2d center = m_parent.get_local_mouse_position();
    const float radius = float(m_brush_radius * wxGetApp().plater()->get_camera().get_zoom());
    if (!m_brush_cursor_circle.is_initialized() || !m_brush_cursor_center.isApprox(center) ||
        std::abs(m_brush_cursor_screen_radius - radius) > EPSILON) {
        m_brush_cursor_center = center;
        m_brush_cursor_screen_radius = radius;
        m_brush_cursor_circle.reset();

        GLModel::Geometry geometry;
        constexpr unsigned int steps = 48;
        const float step_angle = 2.0f * float(PI) / float(steps);
        geometry.format = { GLModel::Geometry::EPrimitiveType::LineLoop, GLModel::Geometry::EVertexLayout::P2 };
        geometry.color = { 0.0f, 0.8f, 0.72f, 1.0f };
        geometry.reserve_vertices(steps);
        geometry.reserve_indices(steps);
        for (unsigned int i = 0; i < steps; ++i) {
            const float angle = float(i) * step_angle;
            geometry.add_vertex(Vec2f(2.0f * ((float(center.x()) + std::cos(angle) * radius) / width - 0.5f),
                                      -2.0f * ((float(center.y()) + std::sin(angle) * radius) / height - 0.5f)));
            geometry.add_index(i);
        }
        m_brush_cursor_circle.init_from(std::move(geometry));
    }

    glsafe(::glDisable(GL_DEPTH_TEST));
    GLShaderProgram* shader = wxGetApp().get_shader("flat");
    if (shader) {
        shader->start_using();
        shader->set_uniform("view_model_matrix", Transform3d::Identity());
        shader->set_uniform("projection_matrix", Transform3d::Identity());
        m_brush_cursor_circle.set_color(m_brush_stroke_active ? ColorRGBA(1.0f, 0.35f, 0.2f, 1.0f) :
                                                                ColorRGBA(0.0f, 0.8f, 0.72f, 1.0f));
        m_brush_cursor_circle.render();
        shader->stop_using();
    }
    glsafe(::glEnable(GL_DEPTH_TEST));
}

bool GLGizmoMeshBoolean::preview_is_current() const
{
    if (!m_preview)
        return false;

    const Selection& selection = m_parent.get_selection();
    const ModelObject* object = m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    const int instance_idx = selection.get_instance_idx();
    if (!object || object->id() != m_preview->object_id || instance_idx < 0 ||
        size_t(instance_idx) >= object->instances.size())
        return false;

    if (m_preview->operation != m_operation_mode)
        return false;
    for (const PreviewPart& part : m_preview->parts) {
        const ModelVolume* volume = find_volume(*object, part.id);
        if (!volume || part.source_mesh != volume->mesh_ptr().get() ||
            part.config_timestamp != static_cast<const ObjectBase&>(volume->config).timestamp() ||
            part.mmu_timestamp != volume->mmu_segmentation_facets.timestamp() ||
            part.support_timestamp != volume->supported_facets.timestamp() ||
            part.seam_timestamp != volume->seam_facets.timestamp() ||
            part.fuzzy_timestamp != volume->fuzzy_skin_facets.timestamp() ||
            !part.transform.isApprox(volume->get_matrix()))
            return false;
    }

    if (m_preview->drawn_cutter)
        return m_operation_mode == MeshBooleanOperation::Difference && m_settings.cutter_kind != CutterKind::Shape &&
               m_preview->cutter_revision == m_cutter_revision &&
               m_preview->cutter_instance_idx == instance_idx &&
               m_preview->cutter_instance_transform.isApprox(object->instances[instance_idx]->get_matrix());

    const auto tool_it = std::find(object->volumes.begin(), object->volumes.end(), m_tool.mv);
    return tool_it != object->volumes.end() && int(tool_it - object->volumes.begin()) == m_tool.volume_idx && m_src.mv != m_tool.mv &&
           m_preview->tool_id == m_tool.mv->id() && m_preview->tool_mesh == m_tool.mv->mesh_ptr().get() &&
           m_preview->tool_transform.isApprox(m_tool.mv->get_matrix());
}

void GLGizmoMeshBoolean::apply_preview()
{
    if (!preview_is_current()) {
        clear_preview();
        return;
    }

    ModelObject* object = m_c->selection_info()->model_object();
    if (m_preview->empty() && m_preview->operation != MeshBooleanOperation::Difference) {
        clear_preview();
        return;
    }

    // An object needs at least one part left.
    int parts_left = count_model_parts(*object);
    for (const PreviewPart& part : m_preview->parts)
        if (!part.unchanged && part.mesh.empty() && find_volume(*object, part.id)->is_model_part())
            --parts_left;
    if (m_preview->delete_input && m_tool.mv && m_tool.mv->is_model_part())
        --parts_left;
    if (parts_left <= 0) {
        clear_preview();
        show_warning(_u8L("The cut would take away the whole object, so nothing was changed."));
        return;
    }

    Preview preview = std::move(*m_preview);
    clear_preview();
    commit_preview(*object, std::move(preview));
}

void GLGizmoMeshBoolean::clear_preview()
{
    cancel_preview_work();
    restore_preview_inputs();
    m_preview.reset();
    m_preview_surfaces.clear();
    m_parent.set_as_dirty();
}

void GLGizmoMeshBoolean::hide_preview_inputs()
{
    if (!m_preview || !m_preview_hidden_volumes.empty() ||
        (m_preview->empty() && m_preview->operation != MeshBooleanOperation::Difference))
        return;
    const int object_idx = m_parent.get_selection().get_object_idx();
    ModelObject* object = m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    if (!object || object_idx < 0)
        return;
    const GLVolumePtrs& volumes = m_parent.get_volumes().volumes;
    auto hide_volume = [&](int volume_idx) {
        if (volume_idx < 0 || size_t(volume_idx) >= object->volumes.size())
            return;
        const ObjectID volume_id = object->volumes[volume_idx]->id();
        for (GLVolume* volume : volumes) {
            if (!volume || volume->object_idx() != object_idx || volume->volume_idx() != volume_idx)
                continue;
            m_preview_hidden_volumes.push_back({ object_idx, volume_idx, volume->instance_idx(), volume_id, volume->is_active });
            volume->is_active = false;
        }
    };
    for (const PreviewPart& part : m_preview->parts)
        if (!part.unchanged)
            for (size_t i = 0; i < object->volumes.size(); ++i)
                if (object->volumes[i]->id() == part.id)
                    hide_volume(int(i));
    if (!m_preview->drawn_cutter)
        hide_volume(m_tool.volume_idx);
}

void GLGizmoMeshBoolean::restore_preview_inputs()
{
    if (m_preview_hidden_volumes.empty())
        return;
    const Model* model = m_parent.get_selection().get_model();
    for (const HiddenPreviewVolume& hidden : m_preview_hidden_volumes) {
        const bool volume_still_exists = model && hidden.object_idx >= 0 &&
            size_t(hidden.object_idx) < model->objects.size() && hidden.volume_idx >= 0 &&
            size_t(hidden.volume_idx) < model->objects[hidden.object_idx]->volumes.size() &&
            model->objects[hidden.object_idx]->volumes[hidden.volume_idx]->id() == hidden.volume_id;
        if (!volume_still_exists)
            continue;
        for (GLVolume* volume : m_parent.get_volumes().volumes) {
            if (volume && volume->object_idx() == hidden.object_idx && volume->volume_idx() == hidden.volume_idx &&
                volume->instance_idx() == hidden.instance_idx) {
                volume->is_active = hidden.was_active;
                break;
            }
        }
    }
    m_preview_hidden_volumes.clear();
    m_parent.set_as_dirty();
}

void GLGizmoMeshBoolean::render_preview()
{
    if (!m_preview || m_preview_surfaces.empty())
        return;
    const ModelObject* object = m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    if (!object)
        return;

    GLShaderProgram* shader = wxGetApp().get_shader("gouraud_light");
    if (!shader)
        return;
    const Camera& camera = wxGetApp().plater()->get_camera();
    const Transform3d view_matrix = camera.get_view_matrix();
    shader->start_using();
    shader->set_uniform("projection_matrix", camera.get_projection_matrix());
    shader->set_uniform("emission_factor", 0.2f);
    glsafe(::glEnable(GL_BLEND));
    glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
    glsafe(::glEnable(GL_POLYGON_OFFSET_FILL));
    glsafe(::glPolygonOffset(-1.f, -1.f));
    std::vector<int> instance_indices;
    for (const HiddenPreviewVolume& hidden : m_preview_hidden_volumes) {
        if (std::find(instance_indices.begin(), instance_indices.end(), hidden.instance_idx) == instance_indices.end())
            instance_indices.push_back(hidden.instance_idx);
    }
    if (instance_indices.empty())
        instance_indices.push_back(m_parent.get_selection().get_instance_idx());
    for (int instance_idx : instance_indices) {
        if (instance_idx < 0 || size_t(instance_idx) >= object->instances.size())
            continue;
        for (PreviewSurface& surface : m_preview_surfaces) {
            const Transform3d model_matrix = object->instances[instance_idx]->get_matrix() *
                                             Geometry::translation_transform(surface.center);
            shader->set_uniform("view_model_matrix", view_matrix * model_matrix);
            const Matrix3d view_normal_matrix = view_matrix.matrix().block(0, 0, 3, 3) *
                                               model_matrix.matrix().block(0, 0, 3, 3).inverse().transpose();
            shader->set_uniform("view_normal_matrix", view_normal_matrix);
            surface.model->set_color(surface.color);
            surface.model->render();
        }
    }
    glsafe(::glDisable(GL_POLYGON_OFFSET_FILL));
    glsafe(::glDisable(GL_BLEND));
    shader->stop_using();
}

void GLGizmoMeshBoolean::on_load(cereal::BinaryInputArchive &ar)
{
    clear_preview();
    ar(m_enable, m_operation_mode, m_selecting_state, m_diff_delete_input, m_inter_delete_input, m_src, m_tool);
    m_polygon_points.clear();
    if (m_operation_mode == MeshBooleanOperation::Union || m_operation_mode == MeshBooleanOperation::Intersection)
        m_operation_mode = MeshBooleanOperation::Difference;
    ModelObject *curr_model_object = m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    m_src.mv = curr_model_object == nullptr || m_src.volume_idx < 0 || size_t(m_src.volume_idx) >= curr_model_object->volumes.size() ?
        nullptr : curr_model_object->volumes[m_src.volume_idx];
    m_tool.mv = curr_model_object == nullptr || m_tool.volume_idx < 0 || size_t(m_tool.volume_idx) >= curr_model_object->volumes.size() ?
        nullptr : curr_model_object->volumes[m_tool.volume_idx];
}

void GLGizmoMeshBoolean::on_save(cereal::BinaryOutputArchive &ar) const
{
    ar(m_enable, m_operation_mode, m_selecting_state, m_diff_delete_input, m_inter_delete_input, m_src, m_tool);
}

ModelVolume* GLGizmoMeshBoolean::add_removed_part(ModelObject& object, PreviewPart& part, const ModelVolume& source)
{
    ModelVolume* volume = object.add_volume(std::move(part.removed_mesh));
    volume->name = source.name;
    volume->config.apply(source.config);
    volume->set_type(source.type());
    volume->set_material_id(source.material_id());
    volume->supported_facets.set_data(std::move(part.removed_annotations.supported));
    volume->seam_facets.set_data(std::move(part.removed_annotations.seam));
    volume->mmu_segmentation_facets.set_data(std::move(part.removed_annotations.mmu));
    volume->fuzzy_skin_facets.set_data(std::move(part.removed_annotations.fuzzy));
    return volume;
}

ModelObject* GLGizmoMeshBoolean::build_removed_object(Model& scratch, const ModelObject& object, Preview& preview) const
{
    const int instance_idx = preview.cutter_instance_idx;
    if (instance_idx < 0 || size_t(instance_idx) >= object.instances.size())
        return nullptr;

    ModelObject* piece = scratch.add_object();
    piece->name = object.name + " - removed";
    piece->input_file = object.input_file;
    piece->config.apply(object.config);

    BoundingBoxf3 bounds;
    for (PreviewPart& part : preview.parts) {
        const ModelVolume* source = find_volume(object, part.id);
        if (part.unchanged || !source)
            continue;
        ModelVolume* volume = nullptr;
        if (part.mesh.empty()) {
            // The whole part goes. Copy it as it is, so text stays editable text and paint is untouched.
            volume = piece->add_volume(*source);
        } else if (!part.removed_mesh.empty()) {
            volume = add_removed_part(*piece, part, *source);
        } else {
            continue;
        }
        bounds.merge(volume->mesh().transformed_bounding_box(volume->get_matrix()));
    }
    if (count_model_parts(*piece) == 0)
        return nullptr;

    // Negative parts, modifiers and support blockers go along where they overlap the piece, or it
    // would print differently from how it did before the cut.
    for (const ModelVolume* volume : object.volumes)
        if (!volume->is_model_part() && volume->id() != preview.tool_id &&
            volume->mesh().transformed_bounding_box(volume->get_matrix()).intersects(bounds))
            piece->add_volume(*volume);

    // Same instance placement as the source, so the piece starts exactly where it was cut out.
    ModelInstance* instance = piece->add_instance(*object.instances[instance_idx]);
    if (piece->volumes.size() == 1) {
        // A lone part is selected as a whole object, which ignores its own transform; move that to the instance.
        ModelVolume* volume = piece->volumes.front();
        instance->set_transformation(Geometry::Transformation(instance->get_matrix() * volume->get_matrix()));
        volume->set_transformation(Geometry::Transformation());
        move_single_part_config_to_object(*piece);
    }
    return piece;
}

void GLGizmoMeshBoolean::commit_preview(ModelObject& object, Preview&& preview)
{
    const int object_idx = m_parent.get_selection().get_object_idx();
    const size_t volumes_before = object.volumes.size();

    // One snapshot, so one Undo takes back every part and the new object together.
    wxGetApp().plater()->take_snapshot("Advanced Cut");

    // Needs the original parts, so before they are replaced.
    Model scratch;
    ModelObject* removed_object = preview.removed_piece == RemovedPiece::Object ? build_removed_object(scratch, object, preview) : nullptr;

    std::string suffix;
    switch (preview.operation)
    {
    case MeshBooleanOperation::Union:
        suffix = " - union";
        break;
    case MeshBooleanOperation::Difference:
        suffix = " - cut";
        break;
    case MeshBooleanOperation::Intersection:
        suffix = " - intersection";
        break;
    default:
        break;
    }

    std::vector<const ModelVolume*> to_delete;
    for (PreviewPart& part : preview.parts) {
        ModelVolume* old_volume = find_volume(object, part.id);
        if (part.unchanged || !old_volume)
            continue;
        if (part.mesh.empty()) {
            to_delete.push_back(old_volume);
            continue;
        }
        // add_volume centers the object-space result and records that center in the
        // new volume transform. Reusing the source offset here would shift the cut.
        ModelVolume* new_volume = object.add_volume(std::move(part.mesh));
        const bool has_suffix = old_volume->name.size() >= suffix.size() &&
            old_volume->name.compare(old_volume->name.size() - suffix.size(), suffix.size(), suffix) == 0;
        new_volume->name = has_suffix ? old_volume->name : old_volume->name + suffix;
        new_volume->set_new_unique_id();
        new_volume->config.apply(old_volume->config);
        new_volume->set_type(old_volume->type());
        new_volume->set_material_id(old_volume->material_id());
        new_volume->supported_facets.set_data(std::move(part.annotations.supported));
        new_volume->seam_facets.set_data(std::move(part.annotations.seam));
        new_volume->mmu_segmentation_facets.set_data(std::move(part.annotations.mmu));
        new_volume->fuzzy_skin_facets.set_data(std::move(part.annotations.fuzzy));

        size_t added = 1;
        if (preview.removed_piece == RemovedPiece::Parts && !part.removed_mesh.empty()) {
            add_removed_part(object, part, *old_volume)->name += " - removed";
            ++added;
        }

        // Take the old part's place in the list. Where parts overlap, the later one wins, so text set
        // into a body has to stay after both halves of that body.
        const auto old_it = std::find(object.volumes.begin(), object.volumes.end(), old_volume);
        const size_t old_idx = size_t(old_it - object.volumes.begin());
        std::rotate(old_it + 1, object.volumes.end() - added, object.volumes.end());
        object.delete_volume(old_idx);
    }
    if (preview.delete_input && m_tool.mv)
        to_delete.push_back(m_tool.mv);
    for (const ModelVolume* volume : to_delete)
        delete_volume(object, volume);

    // The old parts are gone; nothing may point at them while the scene reloads.
    m_src.reset();
    m_tool.reset();
    m_selecting_state = MeshBooleanSelectingState::SelectSource;

    const bool one_part_left = volumes_before > 1 && object.volumes.size() == 1;
    if (one_part_left)
        move_single_part_config_to_object(object);

    wxGetApp().plater()->changed_mesh(object_idx);
    if (removed_object)
        wxGetApp().plater()->add_model_objects({ removed_object });

    // Rebuild the object's rows and keep the whole object selected, ready for the next cut.
    ObjectList* list = wxGetApp().obj_list();
    list->select_item([list, object_idx, one_part_left, &object]() {
        ObjectDataViewModel* rows = list->GetModel();
        if (object.volumes.size() > 1) {
            list->reorder_volumes_and_get_selection(object_idx);
        } else if (one_part_left) {
            list->add_volumes_to_object_in_list(object_idx);
            rows->SetExtruder(wxString::Format("%d", object.config.has("extruder") ? object.config.extruder() : 1),
                              rows->GetItemById(object_idx));
            list->changed_object(object_idx);
        }
        return rows->GetItemById(object_idx);
    });

    // A cut from the right-click menu is done; the tool was only open to make it.
    if (m_menu_cut)
        wxGetApp().CallAfter([]() {
            GLGizmosManager& gizmos = wxGetApp().plater()->get_view3D_canvas3D()->get_gizmos_manager();
            if (gizmos.get_current_type() == GLGizmosManager::MeshBoolean)
                gizmos.reset_all_states();
        });
}


}}
