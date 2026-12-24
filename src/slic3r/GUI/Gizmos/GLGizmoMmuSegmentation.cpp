#include "GLGizmoMmuSegmentation.hpp"

#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/ImGuiWrapper.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/BitmapCache.hpp"
#include "slic3r/GUI/format.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/Collab/CollabSession.hpp"
#include "slic3r/GUI/Widgets/ProgressDialog.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/AutoPaintSegmentation.hpp"
#include "slic3r/Utils/UndoRedo.hpp"


#include <GL/glew.h>
#include <tbb/parallel_for.h>
#include <algorithm>
#include <atomic>
#include <boost/log/trivial.hpp>
#include <chrono>
#include <future>
#include <memory>

namespace Slic3r::GUI {

static inline void show_notification_extruders_limit_exceeded()
{
    wxGetApp()
        .plater()
        ->get_notification_manager()
        ->push_notification(NotificationType::MmSegmentationExceededExtrudersLimit, NotificationManager::NotificationLevel::PrintInfoNotificationLevel,
                            GUI::format(_L("Filament count exceeds the maximum number that painting tool supports. Only the "
                                           "first %1% filaments will be available in painting tool."), GLGizmoMmuSegmentation::EXTRUDERS_LIMIT));
}

static wxString auto_paint_progress_message(AutoPaint::SegmentationStage stage)
{
    switch (stage) {
    case AutoPaint::SegmentationStage::PreparingGeometry: return _L("Preparing model geometry...");
    case AutoPaint::SegmentationStage::AnalyzingShape: return _L("Analyzing shape and thickness...");
    case AutoPaint::SegmentationStage::DetectingBoundaries: return _L("Detecting natural part boundaries...");
    case AutoPaint::SegmentationStage::RefiningRegions: return _L("Refining connected paint regions...");
    case AutoPaint::SegmentationStage::MatchingSymmetry: return _L("Matching mirrored details...");
    case AutoPaint::SegmentationStage::AssigningColors: return _L("Assigning selected colors...");
    case AutoPaint::SegmentationStage::Complete: return _L("Automatic painting complete.");
    }
    return _L("Automatic painting...");
}

// --- Gradient rendering helpers (ported from MixedFilamentBadge) ---

static ImU32 interpolate_ImU32(ImU32 c0, ImU32 c1, double t)
{
    t = std::max(0.0, std::min(1.0, t));
    int r = int(((c0 >> IM_COL32_R_SHIFT) & 0xFF) * (1.0 - t) + ((c1 >> IM_COL32_R_SHIFT) & 0xFF) * t);
    int g = int(((c0 >> IM_COL32_G_SHIFT) & 0xFF) * (1.0 - t) + ((c1 >> IM_COL32_G_SHIFT) & 0xFF) * t);
    int b = int(((c0 >> IM_COL32_B_SHIFT) & 0xFF) * (1.0 - t) + ((c1 >> IM_COL32_B_SHIFT) & 0xFF) * t);
    return IM_COL32(r, g, b, 255);
}

static float bT601_luminance(ImU32 c)
{
    float r = ((c >> IM_COL32_R_SHIFT) & 0xFF) / 255.0f;
    float g = ((c >> IM_COL32_G_SHIFT) & 0xFF) / 255.0f;
    float b = ((c >> IM_COL32_B_SHIFT) & 0xFF) / 255.0f;
    return 0.299f * r + 0.587f * g + 0.114f * b;
}

static bool very_light(ImU32 c)
{
    return ((c >> IM_COL32_R_SHIFT) & 0xFF) > 224
        && ((c >> IM_COL32_G_SHIFT) & 0xFF) > 224
        && ((c >> IM_COL32_B_SHIFT) & 0xFF) > 224;
}

static ImU32 physical_color_to_ImU32(const std::string& hex)
{
    unsigned char rgba[4] = {};
    Slic3r::GUI::BitmapCache::parse_color4(hex, rgba);
    ColorRGBA col(float(rgba[0]) / 255.f, float(rgba[1]) / 255.f, float(rgba[2]) / 255.f, float(rgba[3]) / 255.f);
    return ImGuiWrapper::to_ImU32(col);
}

void GLGizmoMmuSegmentation::on_opening()
{
    if (get_extruders_colors().size() > GLGizmoMmuSegmentation::EXTRUDERS_LIMIT)
        show_notification_extruders_limit_exceeded();
}

void GLGizmoMmuSegmentation::on_shutdown()
{
    m_parent.use_slope(false);
    m_parent.toggle_model_objects_visibility(true);
    m_selector_sources.clear();
}

std::string GLGizmoMmuSegmentation::on_get_name() const
{
    return _u8L("Color Painting");
}

bool GLGizmoMmuSegmentation::on_is_selectable() const
{
    return (wxGetApp().preset_bundle->printers.get_edited_preset().printer_technology() == ptFFF
            && /*wxGetApp().get_mode() != comSimple && */wxGetApp().filaments_cnt() > 1);
}

bool GLGizmoMmuSegmentation::on_is_activable() const
{
    const Selection& selection = m_parent.get_selection();
    return !selection.is_empty() && (selection.is_single_full_instance() || selection.is_any_volume()) && wxGetApp().filaments_cnt() > 1;
}

//BBS: use the global one in 3DScene.cpp
/*static std::vector<ColorRGBA> get_extruders_colors()
{
    unsigned char                     rgb_color[3] = {};
    std::vector<std::string>          colors       = Slic3r::GUI::wxGetApp().plater()->get_extruder_colors_from_plater_config();
    std::vector<ColorRGBA> colors_out(colors.size());
    for (const std::string &color : colors) {
        Slic3r::GUI::BitmapCache::parse_color(color, rgb_color);
        size_t color_idx      = &color - &colors.front();
        colors_out[color_idx] = {float(rgb_color[0]) / 255.f, float(rgb_color[1]) / 255.f, float(rgb_color[2]) / 255.f, 1.f};
    }

    return colors_out;
}*/

static std::vector<int> get_extruder_id_for_volumes(const ModelObject &model_object)
{
    std::vector<int> extruders_idx;
    extruders_idx.reserve(model_object.volumes.size());
    for (const ModelVolume *model_volume : model_object.volumes) {
        if (!model_volume->is_model_part())
            continue;

        extruders_idx.emplace_back(model_volume->extruder_id());
    }

    return extruders_idx;
}

static std::vector<unsigned int> get_display_filament_ids(size_t total_filaments)
{
    std::vector<unsigned int> ordered_filament_ids;
    if (wxGetApp().plater() != nullptr)
        ordered_filament_ids = wxGetApp().plater()->sidebar().get_ui_ordered_filament_ids();

    std::vector<unsigned int> sanitized_filament_ids;
    sanitized_filament_ids.reserve(total_filaments);
    std::vector<bool> used_filament_ids(total_filaments + 1, false);
    for (const unsigned int filament_id : ordered_filament_ids) {
        if (filament_id == 0 || filament_id > total_filaments || used_filament_ids[filament_id])
            continue;
        used_filament_ids[filament_id] = true;
        sanitized_filament_ids.emplace_back(filament_id);
    }

    for (unsigned int filament_id = 1; filament_id <= total_filaments; ++filament_id) {
        if (!used_filament_ids[filament_id])
            sanitized_filament_ids.emplace_back(filament_id);
    }

    return sanitized_filament_ids;
}

void GLGizmoMmuSegmentation::init_extruders_data(const std::vector<ColorRGBA> &extruder_colors)
{
    const unsigned int old_selected_filament_id =
        m_selected_extruder_idx < m_display_filament_ids.size() ? m_display_filament_ids[m_selected_extruder_idx] :
        (m_selected_extruder_idx < m_extruders_colors.size() ? unsigned(m_selected_extruder_idx + 1) : 0);

    m_extruders_colors = extruder_colors;
    m_display_filament_ids = get_display_filament_ids(m_extruders_colors.size());

    const size_t old_auto_paint_filament_count = m_auto_paint_filaments.size();
    m_auto_paint_filaments.resize(m_extruders_colors.size(), true);
    for (size_t filament_idx = old_auto_paint_filament_count; filament_idx < m_auto_paint_filaments.size(); ++filament_idx)
        m_auto_paint_filaments[filament_idx] = true;

    m_selected_extruder_idx = 0;
    if (!m_display_filament_ids.empty()) {
        auto selected_it = std::find(m_display_filament_ids.begin(), m_display_filament_ids.end(), old_selected_filament_id);
        if (selected_it != m_display_filament_ids.end())
            m_selected_extruder_idx = size_t(std::distance(m_display_filament_ids.begin(), selected_it));
    }

    // keep remap table consistent with current extruder count
    m_extruder_remap.resize(m_display_filament_ids.size());
    for (size_t i = 0; i < m_extruder_remap.size(); ++i)
        m_extruder_remap[i] = i;

    // Build minimal display context for gradient rendering
    std::vector<std::string> physical_hex = wxGetApp().plater()->get_extruder_colors_from_plater_config(nullptr, false);
    // Only physical_colors is used for gradient rendering; other fields intentionally at defaults
    m_mixed_display_context = MixedFilamentDisplayContext{physical_hex.size(), std::move(physical_hex), {}, {}, false};
}

void GLGizmoMmuSegmentation::init_extruders_data()
{
    init_extruders_data(get_extruders_colors());
}

bool GLGizmoMmuSegmentation::on_init()
{
    // BBS
    m_shortcut_key = WXK_CONTROL_N;

    // FIXME: maybe should be using GUI::shortkey_ctrl_prefix() or equivalent?
    const wxString ctrl  = _L("Ctrl+");
    // FIXME: maybe should be using GUI::shortkey_alt_prefix() or equivalent?
    const wxString alt   = _L("Alt+");
    const wxString shift = _L("Shift+");

    m_desc["clipping_of_view_caption"] = alt + _L("Mouse wheel");
    m_desc["clipping_of_view"]     = _L("Section view");
    m_desc["reset_direction"]     = _L("Reset direction");
    m_desc["cursor_size_caption"]  = ctrl + _L("Mouse wheel");
    m_desc["cursor_size"]          = _L("Pen size");
    m_desc["cursor_type"]          = _L("Pen shape");

    m_desc["paint_caption"]        = _L("Left mouse button");
    m_desc["paint"]                = _L("Paint");
    m_desc["erase_caption"]        = shift + _L("Left mouse button");
    m_desc["erase"]                = _L("Erase");
    m_desc["shortcut_key_caption"] = _L("Key 1~9");
    m_desc["shortcut_key"]         = _L("Choose filament");
    m_desc["edge_detection"]       = _L("Edge detection");
    m_desc["gap_area_caption"]     = ctrl + _L("Mouse wheel");
    m_desc["gap_area"]             = _L("Gap area");
    m_desc["perform"]              = _L("Perform");

    m_desc["remove_all"]           = _L("Erase all painting");
    m_desc["circle"]               = _L("Circle");
    m_desc["sphere"]               = _L("Sphere");
    m_desc["pointer"]              = _L("Triangles");

    m_desc["filaments"]            = _L("Filaments");
    m_desc["tool_type"]            = _L("Tool type");
    m_desc["tool_brush"]           = _L("Brush");
    m_desc["tool_smart_fill"]      = _L("Smart fill");
    m_desc["tool_bucket_fill"]     = _L("Bucket fill");
    m_desc["tool_magic_fill"]      = _L("Magic fill");
    m_desc["magic_fill_tooltip"]   = _L("Recolor the connected area under the cursor. The fill crosses geometry edges but stops at every existing color boundary.");

    m_desc["smart_fill_angle_caption"] = ctrl + _L("Mouse wheel");
    m_desc["smart_fill_angle"]     = _L("Smart fill angle");

    m_desc["height_range_caption"] = ctrl + _L("Mouse wheel");
    m_desc["height_range"]         = _L("Height range");
    m_desc["deep_height_range"]    = _L("Full depth height range");
    m_desc["deep_height_range_tooltip"] = _L("Paint a band of the model around the cursor height, all the way through: outer skin, inner walls and "
                                             "separate internal shells alike, whatever is connected to what and regardless of which side faces the "
                                             "camera. Use it to replace colors that are stuck on internal geometry. Ctrl + mouse wheel changes the "
                                             "band thickness.");

    //add toggle wire frame hint
    m_desc["toggle_wireframe_caption"]        = alt + shift + _L("Enter");
    m_desc["toggle_wireframe"]                = _L("Toggle Wireframe");

    // Filament remapping descriptions
    m_desc["perform_remap"]                   = _L("Remap filaments");
    m_desc["remap"]                           = _L("Remap");
    m_desc["cancel_remap"]                    = _L("Cancel");

    // Replace-only painting descriptions
    m_desc["replace_only"]                    = _L("Replace only");
    m_desc["replace_only_tooltip"]            = _L("Paint over one filament only. Every tool then recolors just the chosen "
                                                   "filament and leaves the other colors in the painted area untouched.");
    m_desc["replace_source"]                  = _L("Filament to replace");

    // Geometry-aware automatic painting descriptions
    m_desc["auto_paint_colors"]   = _L("Automatic painting colors");
    m_desc["auto_paint_boundary"] = _L("Part detail");
    m_desc["auto_paint"]          = _L("Auto paint model");
    m_desc["auto_paint_tooltip"]  = _L("Replace the current painting by detecting natural parts from concave seams and modeled "
                                        "creases, then distribute the selected colors across those parts. Higher detail keeps "
                                        "smaller parts separate.");

    // Despeckle descriptions
    m_desc["speck_remove"]         = _L("Remove specks");
    m_desc["speck_size"]           = _L("Speck size");
    m_desc["speck_line_width"]     = _L("Line width");
    m_desc["speck_lines_selected_only"]         = _L("Only lines of the selected color");
    m_desc["speck_lines_selected_only_tooltip"] = _L("Remove only the thin lines painted with the selected filament. A stray "
                                                     "line can be as wide as a trim of another color that should stay, so "
                                                     "pick the color of the lines to get rid of.");
    m_desc["speck_blend_radius"]   = _L("Blend radius");
    m_desc["speck_tooltip"]        = _L("Merge small stray patches of color into the color mostly around them, on the whole object. "
                                        "Every patch of one color up to the given area is repainted with the color that dominates the "
                                        "surface around it, in every direction, within the blend radius. Nearer and larger areas "
                                        "count for more. Every line, dash or thin strip narrower than the line width (0 to keep them) "
                                        "is filled by the colors along its sides. Separate painted parts without any neighbor are kept.");

    // Smooth edges descriptions
    m_desc["smooth_edges"]         = _L("Smooth edges");
    m_desc["smooth_radius"]        = _L("Smooth radius");
    m_desc["smooth_edges_tooltip"] = _L("Round off the jagged borders between colors, on the whole object. The surface along every border "
                                        "is refined, and each piece then takes the color that dominates the area around it within the "
                                        "smooth radius. Corners get rounded, and tabs and notches narrower than about the radius "
                                        "disappear. Use a small radius to keep fine details.");

    init_extruders_data();

    return true;
}

GLGizmoMmuSegmentation::GLGizmoMmuSegmentation(GLCanvas3D& parent, const std::string& icon_filename, unsigned int sprite_id)
    : GLGizmoPainterBase(parent, icon_filename, sprite_id), m_current_tool(ImGui::CircleButtonIcon)
{
}

void GLGizmoMmuSegmentation::render_painter_gizmo()
{
    const Selection& selection = m_parent.get_selection();

    glsafe(::glEnable(GL_BLEND));
    glsafe(::glEnable(GL_DEPTH_TEST));

    render_triangles(selection);

    m_c->object_clipper()->render_cut();
    m_c->instances_hider()->render_cut();
    if (m_current_tool != ImGui::PolygonButtonIcon)
        render_cursor();
    render_collab_cursors();

    glsafe(::glDisable(GL_BLEND));
}

bool GLGizmoMmuSegmentation::gizmo_event(SLAGizmoEventType action, const Vec2d& mouse_position,
                                         bool shift_down, bool alt_down, bool control_down)
{
    if (m_current_tool != ImGui::PolygonButtonIcon)
        return GLGizmoPainterBase::gizmo_event(action, mouse_position, shift_down, alt_down, control_down);
    if (action != SLAGizmoEventType::Escape || m_polygon_points.empty())
        return false;
    m_polygon_points.clear();
    m_parent.set_as_dirty();
    return true;
}

bool GLGizmoMmuSegmentation::on_mouse(const wxMouseEvent& event)
{
    if (m_current_tool != ImGui::PolygonButtonIcon)
        return GLGizmoPainterBase::on_mouse(event);

    if (event.RightDown() && !m_polygon_points.empty()) {
        m_polygon_points.clear();
        m_parent.set_as_dirty();
        return true;
    }
    if (event.Moving() && !m_polygon_points.empty())
        m_parent.set_as_dirty();
    if (event.ControlDown() || event.CmdDown())
        return false;
    if (event.LeftDown() || event.LeftDClick()) {
        const Vec2d point(event.GetX(), event.GetY());
        if (m_polygon_points.empty() || (point - m_polygon_points.back()).squaredNorm() > 16.)
            m_polygon_points.push_back(point);
        if (event.LeftDClick() && m_polygon_points.size() >= 3) {
            paint_polygon(m_polygon_points);
            m_polygon_points.clear();
        }
        m_parent.set_as_dirty();
        return true;
    }
    return event.LeftUp() || (event.Dragging() && event.LeftIsDown());
}

void GLGizmoMmuSegmentation::data_changed(bool is_serializing)
{
    m_polygon_points.clear();
    GLGizmoPainterBase::data_changed(is_serializing);
    if (m_state != On || wxGetApp().preset_bundle->printers.get_edited_preset().printer_technology() != ptFFF || wxGetApp().extruders_edited_cnt() <= 1)
        return;

    ModelObject* model_object = m_c->selection_info()->model_object();
    const std::vector<ColorRGBA> current_extruder_colors = get_extruders_colors();
    const int prev_extruders_count = int(m_extruders_colors.size());
    const int current_extruders_count = int(current_extruder_colors.size());
    const std::vector<unsigned int> current_display_filament_ids = get_display_filament_ids(current_extruder_colors.size());
    if (prev_extruders_count != current_extruders_count) {
        if (current_extruder_colors.size() > GLGizmoMmuSegmentation::EXTRUDERS_LIMIT)
            show_notification_extruders_limit_exceeded();

        this->init_extruders_data(current_extruder_colors);
        // Reinitialize triangle selectors because of change of extruder count need also change the size of GLIndexedVertexArray
        if (prev_extruders_count != current_extruders_count)
            this->init_model_triangle_selectors();
    }
    else if (current_extruder_colors != m_extruders_colors) {
        this->init_extruders_data(current_extruder_colors);
        this->update_triangle_selectors_colors();
    }
    else if (current_display_filament_ids != m_display_filament_ids) {
        this->init_extruders_data(current_extruder_colors);
    }
    else if (model_object != nullptr && get_extruder_id_for_volumes(*model_object) != m_volumes_extruder_idxs) {
        this->init_model_triangle_selectors();
    }
}

// BBS
void GLGizmoMmuSegmentation::refresh_from_model()
{
    // Same reload pairing data_changed() uses on extruder-count changes, but
    // unconditional: palette/painting rewrites that keep the total count must also
    // re-deserialize the selector states, or the stale editing copy would keep
    // rendering the old mapping and its next update_model_object() would write
    // that stale copy back over the model.
    init_extruders_data();
    init_model_triangle_selectors();
}

bool GLGizmoMmuSegmentation::on_number_key_down(int number)
{
    int extruder_idx = number - 1;
    if (extruder_idx >= 0 && size_t(extruder_idx) < m_display_filament_ids.size())
        m_selected_extruder_idx = extruder_idx;

    return true;
}

bool GLGizmoMmuSegmentation::on_key_down_select_tool_type(int keyCode)
{
    wchar_t selectedTool = 0;
    switch (keyCode)
    {
    case 'F':
        selectedTool = ImGui::FillButtonIcon;
        break;
    case 'T':
        selectedTool = ImGui::TriangleButtonIcon;
        break;
    case 'S':
        selectedTool = ImGui::SphereButtonIcon;
        break;
    case 'C':
        selectedTool = ImGui::CircleButtonIcon;
        break;
    case 'H':
        selectedTool = ImGui::HeightRangeIcon;
        break;
    case 'G':
        selectedTool = ImGui::GapFillIcon;
        break;
    case 'M':
        m_current_tool = ImGui::MagicFillButtonIcon;
        break;
    case 'D':
        m_current_tool = ImGui::DeepHeightRangeIcon;
        break;
    default:
        return false;
    }

    if (selectedTool != m_current_tool)
    {
        const wchar_t oldTool = m_current_tool;
        // Keep the drag painting with the new tool as a separate stroke.
        SplitPaintingStroke();
        m_current_tool = selectedTool;
        tool_changed(oldTool, m_current_tool);
    }
    return true;
}

static void render_extruders_combo(const std::string& label,
                                   const std::vector<std::string>& extruders,
                                   const std::vector<ColorRGBA>& extruders_colors,
                                   size_t& selection_idx)
{
    assert(!extruders_colors.empty());
    assert(extruders.size() == extruders_colors.size());

    size_t selection_out = selection_idx;
    // It is necessary to use BeginGroup(). Otherwise, when using SameLine() is called, then other items will be drawn inside the combobox.
    ImGui::BeginGroup();
    ImVec2 combo_pos = ImGui::GetCursorScreenPos();
    if (ImGui::BeginCombo(label.c_str(), "")) {
        for (size_t extruder_idx = 0; extruder_idx < extruders.size(); ++extruder_idx) {
            ImGui::PushID(int(extruder_idx));
            ImVec2 start_position = ImGui::GetCursorScreenPos();

            if (ImGui::Selectable("", extruder_idx == selection_idx))
                selection_out = extruder_idx;

            ImGui::SameLine();
            ImGuiStyle &style  = ImGui::GetStyle();
            float       height = ImGui::GetTextLineHeight();
            ImGui::GetWindowDrawList()->AddRectFilled(start_position, ImVec2(start_position.x + height + height / 2, start_position.y + height), ImGuiWrapper::to_ImU32(extruders_colors[extruder_idx]));
            ImGui::GetWindowDrawList()->AddRect(start_position, ImVec2(start_position.x + height + height / 2, start_position.y + height), IM_COL32_BLACK);

            ImGui::SetCursorScreenPos(ImVec2(start_position.x + height + height / 2 + style.FramePadding.x, start_position.y));
            ImGui::Text("%s", extruders[extruder_idx].c_str());
            ImGui::PopID();
        }

        ImGui::EndCombo();
    }

    ImVec2      backup_pos = ImGui::GetCursorScreenPos();
    ImGuiStyle &style      = ImGui::GetStyle();

    ImGui::SetCursorScreenPos(ImVec2(combo_pos.x + style.FramePadding.x, combo_pos.y + style.FramePadding.y));
    ImVec2 p      = ImGui::GetCursorScreenPos();
    float  height = ImGui::GetTextLineHeight();

    ImGui::GetWindowDrawList()->AddRectFilled(p, ImVec2(p.x + height + height / 2, p.y + height), ImGuiWrapper::to_ImU32(extruders_colors[selection_idx]));
    ImGui::GetWindowDrawList()->AddRect(p, ImVec2(p.x + height + height / 2, p.y + height), IM_COL32_BLACK);

    ImGui::SetCursorScreenPos(ImVec2(p.x + height + height / 2 + style.FramePadding.x, p.y));
    ImGui::Text("%s", extruders[selection_out].c_str());
    ImGui::SetCursorScreenPos(backup_pos);
    ImGui::EndGroup();

    selection_idx = selection_out;
}

void GLGizmoMmuSegmentation::show_tooltip_information(float caption_max, float x, float y)
{
    ImTextureID normal_id = m_parent.get_gizmos_manager().get_icon_texture_id(GLGizmosManager::MENU_ICON_NAME::IC_TOOLBAR_TOOLTIP);
    ImTextureID hover_id  = m_parent.get_gizmos_manager().get_icon_texture_id(GLGizmosManager::MENU_ICON_NAME::IC_TOOLBAR_TOOLTIP_HOVER);

    caption_max += m_imgui->calc_text_size(std::string_view{": "}).x + 15.f;

    float  scale       = m_parent.get_scale();
    ImVec2 button_size = ImVec2(25 * scale, 25 * scale); // ORCA: Use exact resolution will prevent blur on icon
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {0, 0}); // ORCA: Dont add padding
    ImGui::ImageButton3(normal_id, hover_id, button_size);

    if (ImGui::IsItemHovered()) {
        ImGui::BeginTooltip2(ImVec2(x, y));
        auto draw_text_with_caption = [this, &caption_max](const wxString &caption, const wxString &text) {
            m_imgui->text_colored(ImGuiWrapper::COL_ACTIVE, caption);
            ImGui::SameLine(caption_max);
            m_imgui->text_colored(ImGuiWrapper::COL_WINDOW_BG, text);
        };

        std::vector<std::string> tip_items;
        switch (m_tool_type) {
            case ToolType::BRUSH:
                if (m_cursor_type == TriangleSelector::CursorType::HEIGHT_RANGE || m_cursor_type == TriangleSelector::CursorType::HEIGHT_RANGE_DEEP)
                    tip_items = {"paint", "erase", "height_range", "clipping_of_view", "toggle_wireframe"};
                else
                    tip_items = {"paint", "erase", "cursor_size", "clipping_of_view", "toggle_wireframe"};
                break;
            case ToolType::BUCKET_FILL: 
                tip_items = {"paint", "erase", "smart_fill_angle", "clipping_of_view", "toggle_wireframe"};
                break;
            case ToolType::MAGIC_FILL:
                tip_items = {"paint", "erase", "clipping_of_view", "toggle_wireframe"};
                break;
            case ToolType::SMART_FILL:
                // TODO:
                break;
            case ToolType::GAP_FILL:
                tip_items = {"gap_area", "toggle_wireframe"};
                break;
            default:
                break;
        }
        for (const auto &t : tip_items) draw_text_with_caption(m_desc.at(t + "_caption") + ": ", m_desc.at(t));
        ImGui::EndTooltip();
    }
    ImGui::PopStyleVar(2);
}

void GLGizmoMmuSegmentation::on_render_input_window(float x, float y, float bottom_limit)
{
    if (!m_c->selection_info()->model_object()) return;

    const float approx_height = m_imgui->scaled(31.0f);
    y = std::min(y, bottom_limit - approx_height);
    GizmoImguiSetNextWIndowPos(x, y, ImGuiCond_Always);

    wchar_t old_tool = m_current_tool;

    // BBS
    ImGuiWrapper::push_toolbar_style(m_parent.get_scale());
    GizmoImguiBegin(get_name(), ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar);

    // First calculate width of all the texts that are could possibly be shown. We will decide set the dialog width based on that:
    const float space_size = m_imgui->get_style_scaling() * 8;
    const float clipping_slider_left  = std::max(m_imgui->calc_text_size(m_desc.at("clipping_of_view")).x + m_imgui->scaled(1.5f),
        m_imgui->calc_text_size(m_desc.at("reset_direction")).x + m_imgui->scaled(1.5f) + ImGui::GetStyle().FramePadding.x * 2);
    const float cursor_slider_left = m_imgui->calc_text_size(m_desc.at("cursor_size")).x + m_imgui->scaled(1.5f);
    const float smart_fill_slider_left = m_imgui->calc_text_size(m_desc.at("smart_fill_angle")).x + m_imgui->scaled(1.5f);
    const float edge_detect_slider_left = m_imgui->calc_text_size(m_desc.at("edge_detection")).x + m_imgui->scaled(1.f);
    const float gap_area_slider_left = m_imgui->calc_text_size(m_desc.at("gap_area")).x + m_imgui->scaled(1.5f) + space_size;
    const float height_range_slider_left = m_imgui->calc_text_size(m_desc.at("height_range")).x + m_imgui->scaled(2.f);

    const float remove_btn_width = m_imgui->calc_text_size(m_desc.at("remove_all")).x + m_imgui->scaled(1.f);
    const float filter_btn_width = m_imgui->calc_text_size(m_desc.at("perform")).x + m_imgui->scaled(1.f);
    const float remap_btn_width = m_imgui->calc_text_size(m_desc.at("perform_remap")).x + m_imgui->scaled(1.f);
    const float auto_paint_width = std::max(m_imgui->calc_text_size(m_desc.at("auto_paint_colors")).x,
                                            m_imgui->calc_text_size(m_desc.at("auto_paint")).x) + m_imgui->scaled(1.f);
    const float buttons_width = remove_btn_width + filter_btn_width + remap_btn_width + m_imgui->scaled(2.f);
    const float minimal_slider_width = m_imgui->scaled(4.f);
    const float color_button_width = m_imgui->calc_text_size(std::string_view{""}).x + m_imgui->scaled(1.75f);
    const size_t total_filament_count = m_extruders_colors.size();
    const std::string max_filament_label = std::to_string(std::max<size_t>(total_filament_count, 1));
    const ImVec2 max_filament_label_size = ImGui::CalcTextSize(max_filament_label.c_str(), NULL, true);

    float caption_max = 0.f;
    float total_text_max = 0.f;
    for (const auto &t : std::array<std::string, 6>{"paint", "erase", "cursor_size", "smart_fill_angle", "height_range", "clipping_of_view"}) {
        caption_max = std::max(caption_max, m_imgui->calc_text_size(m_desc[t + "_caption"]).x);
        total_text_max = std::max(total_text_max, m_imgui->calc_text_size(m_desc[t]).x);
    }
    total_text_max += caption_max + m_imgui->scaled(1.f);
    caption_max += m_imgui->scaled(1.f);

    const float circle_max_width = std::max(clipping_slider_left,cursor_slider_left);
    const float height_max_width = std::max(clipping_slider_left,height_range_slider_left);
    const float sliders_left_width = std::max(smart_fill_slider_left,
                                         std::max(cursor_slider_left, std::max(edge_detect_slider_left, std::max(gap_area_slider_left, std::max(height_range_slider_left,
                                                                                                                                              clipping_slider_left))))) + space_size;
    const float slider_icon_width = m_imgui->get_slider_icon_size().x;
    float window_width = minimal_slider_width + sliders_left_width + slider_icon_width;
    const int max_filament_items_per_line = 8;
    const float empty_button_width = m_imgui->calc_button_size("").x;
    const float filament_item_width = std::max(empty_button_width, max_filament_label_size.x + m_imgui->scaled(1.4f)) + m_imgui->scaled(1.5f);

    window_width = std::max(window_width, total_text_max);
    window_width = std::max(window_width, buttons_width);
    window_width = std::max(window_width, auto_paint_width);
    window_width = std::max(window_width, max_filament_items_per_line * filament_item_width + +m_imgui->scaled(0.5f));
    // The row of tool buttons: nine tools, spaced the way the button loop below places them.
    window_width = std::max(window_width, 9.f * (empty_button_width + m_imgui->scaled(1.75f)) + m_imgui->scaled(1.5f));

    const float sliders_width = m_imgui->scaled(7.0f);
    const float drag_left_width = ImGui::GetStyle().WindowPadding.x + sliders_width - space_size;

    const float max_tooltip_width = ImGui::GetFontSize() * 20.0f;
    ImDrawList * draw_list = ImGui::GetWindowDrawList();
    ImVec2 pos = ImGui::GetCursorScreenPos();
    static float color_button_high  = 25.0;
    draw_list->AddRectFilled({pos.x - 10.0f, pos.y - 7.0f}, {pos.x + window_width + ImGui::GetFrameHeight(), pos.y + color_button_high}, ImGui::GetColorU32(ImGuiCol_FrameBgActive, 1.0f), 5.0f);

    float color_button = ImGui::GetCursorPos().y;

    m_imgui->text(m_desc.at("filaments"));

    float start_pos_x = ImGui::GetCursorPos().x;
    size_t n_extruder_colors = std::min(GLGizmoMmuSegmentation::EXTRUDERS_LIMIT, m_display_filament_ids.size());
    for (size_t extruder_idx = 0; extruder_idx < n_extruder_colors; ++extruder_idx) {
        const unsigned int actual_filament_id = m_display_filament_ids[extruder_idx];
        if (actual_filament_id == 0 || actual_filament_id > m_extruders_colors.size())
            continue;
        const ColorRGBA &extruder_color = m_extruders_colors[actual_filament_id - 1];
        ImVec4           color_vec      = ImGuiWrapper::to_ImVec4(extruder_color);
        std::string color_label = std::string("##extruder color ") + std::to_string(extruder_idx);
        std::string item_text = std::to_string(extruder_idx + 1);
        const ImVec2 label_size = ImGui::CalcTextSize(item_text.c_str(), NULL, true);

        const ImVec2 button_size(max_filament_label_size.x + m_imgui->scaled(0.5f), 0.f);

        // --- Gradient eligibility check ---
        const MixedFilament* mf_data = nullptr;
        if (const auto* pb = wxGetApp().preset_bundle) {
            size_t num_phys = static_cast<size_t>(std::max(wxGetApp().filaments_cnt(), 0));
            mf_data = pb->mixed_filaments.mixed_filament_from_id(actual_filament_id, num_phys);
        }
        const bool is_gradient = mf_data && is_simple_gradient(*mf_data);

        float button_offset = start_pos_x;
        if (extruder_idx % max_filament_items_per_line != 0) {
            button_offset += filament_item_width * (extruder_idx % max_filament_items_per_line);
            ImGui::SameLine(button_offset);
        }

        if (is_gradient) {
            // --- Gradient path: ColorButton for sizing + interaction, then draw gradient on top ---
            // Resolve gradient endpoint colors first
            ImU32 phys_a = IM_COL32(0x26, 0xA6, 0x9A, 255);
            ImU32 phys_b = IM_COL32(0x26, 0xA6, 0x9A, 255);
            if (mf_data->component_a > 0 && mf_data->component_a <= m_mixed_display_context.physical_colors.size())
                phys_a = physical_color_to_ImU32(m_mixed_display_context.physical_colors[mf_data->component_a - 1]);
            if (mf_data->component_b > 0 && mf_data->component_b <= m_mixed_display_context.physical_colors.size())
                phys_b = physical_color_to_ImU32(m_mixed_display_context.physical_colors[mf_data->component_b - 1]);
            bool a_to_b = mf_data->gradient_start >= mf_data->gradient_end;
            ImU32 bottom_col = a_to_b ? phys_a : phys_b;
            ImU32 top_col    = a_to_b ? phys_b : phys_a;

            // Average color for ColorButton's solid fill (hidden by gradient overlay)
            int avg_r = int((((bottom_col >> IM_COL32_R_SHIFT) & 0xFF) + ((top_col >> IM_COL32_R_SHIFT) & 0xFF)) / 2);
            int avg_g = int((((bottom_col >> IM_COL32_G_SHIFT) & 0xFF) + ((top_col >> IM_COL32_G_SHIFT) & 0xFF)) / 2);
            int avg_b = int((((bottom_col >> IM_COL32_B_SHIFT) & 0xFF) + ((top_col >> IM_COL32_B_SHIFT) & 0xFF)) / 2);
            ImVec4 avg_color_vec(float(avg_r) / 255.f, float(avg_g) / 255.f, float(avg_b) / 255.f, 1.f);

            // ColorButton provides exact sizing, click detection, border, and cursor advance
            ImGuiColorEditFlags flags = ImGuiColorEditFlags_NoAlpha | ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel | ImGuiColorEditFlags_NoPicker | ImGuiColorEditFlags_NoTooltip;
            if (m_selected_extruder_idx != extruder_idx) flags |= ImGuiColorEditFlags_NoBorder;
            #ifdef __APPLE__
                ImGui::PushStyleColor(ImGuiCol_FrameBg, ImGuiWrapper::COL_ORCA);
                ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
                ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.0);
                bool color_picked = ImGui::ColorButton(color_label.c_str(), avg_color_vec, flags, button_size);
                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor(1);
            #else
                ImGui::PushStyleColor(ImGuiCol_FrameBg, ImGuiWrapper::COL_ORCA);
                ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0);
                ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 2.0);
                bool color_picked = ImGui::ColorButton(color_label.c_str(), avg_color_vec, flags, button_size);
                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor(1);
            #endif
            color_button_high = ImGui::GetCursorPos().y - color_button - 2.0;
            if (color_picked) { m_selected_extruder_idx = extruder_idx; }

            // Draw gradient slightly inset to match solid color block visual size
            ImVec2 btn_min = ImGui::GetItemRectMin();
            ImVec2 btn_max = ImGui::GetItemRectMax();
            const float inset = 2.5f;
            ImVec2 fill_min(btn_min.x + inset, btn_min.y + inset);
            ImVec2 fill_max(btn_max.x - inset, btn_max.y - inset);
            float fill_h = fill_max.y - fill_min.y;

            // Per-scanline gradient fill (pos=0 bottom, pos=1 top)
            if (fill_h > 0.0f) {
                for (int y_i = 0; y_i < int(std::round(fill_h)); ++y_i) {
                    double pos = 1.0 - double(y_i) / double(fill_h);
                    ImU32 c = interpolate_ImU32(bottom_col, top_col, pos);
                    draw_list->AddRectFilled(
                        ImVec2(fill_min.x, fill_min.y + float(y_i)),
                        ImVec2(fill_max.x, fill_min.y + float(y_i + 1)), c);
                }
            }

            // Very-light gradient border
            if (very_light(bottom_col) && very_light(top_col))
                draw_list->AddRect(fill_min, fill_max, IM_COL32(128, 128, 128, 255), ImGui::GetStyle().FrameRounding, 0, 1.0f);

            // Tooltip
            if (ImGui::IsItemHovered()) {
                if (extruder_idx < 9)
                    m_imgui->tooltip(_L("Shortcut Key ") + std::to_string(extruder_idx + 1), max_tooltip_width);
                else
                    m_imgui->tooltip(wxString::Format(_L("Filament %d"), int(extruder_idx + 1)), max_tooltip_width);
            }

            // Number text centered on button
            float lum_avg = (bT601_luminance(bottom_col) + bT601_luminance(top_col)) * 0.5f;
            ImU32 text_col = (lum_avg < 0.51f) ? IM_COL32(255, 255, 255, 255) : IM_COL32(0, 0, 0, 255);
            float text_w = ImGui::CalcTextSize(item_text.c_str()).x;
            draw_list->AddText(ImGui::GetFont(), ImGui::GetFontSize(),
                ImVec2(btn_min.x + (btn_max.x - btn_min.x - text_w) / 2.f,
                       btn_min.y + (btn_max.y - btn_min.y - ImGui::GetFontSize()) / 2.f),
                text_col, item_text.c_str());

        } else {
        // draw filament background
        ImGuiColorEditFlags flags = ImGuiColorEditFlags_NoAlpha | ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel | ImGuiColorEditFlags_NoPicker | ImGuiColorEditFlags_NoTooltip;
        if (m_selected_extruder_idx != extruder_idx) flags |= ImGuiColorEditFlags_NoBorder;
        #ifdef __APPLE__
            ImGui::PushStyleColor(ImGuiCol_FrameBg, ImGuiWrapper::COL_ORCA); // ORCA use orca color for selected filament border
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.0);
            bool color_picked = ImGui::ColorButton(color_label.c_str(), color_vec, flags, button_size);
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(1);
        #else
            ImGui::PushStyleColor(ImGuiCol_FrameBg, ImGuiWrapper::COL_ORCA); // ORCA use orca color for selected filament border
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 2.0);
            bool color_picked = ImGui::ColorButton(color_label.c_str(), color_vec, flags, button_size);
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(1);
        #endif
        color_button_high = ImGui::GetCursorPos().y - color_button - 2.0;
        if (color_picked) { m_selected_extruder_idx = extruder_idx; }

        if (ImGui::IsItemHovered()) {
            if (extruder_idx < 9)
                m_imgui->tooltip(_L("Shortcut Key ") + std::to_string(extruder_idx + 1), max_tooltip_width);
            else
                m_imgui->tooltip(wxString::Format(_L("Filament %d"), int(extruder_idx + 1)), max_tooltip_width);
        }

        // draw filament id
        float gray = 0.299 * extruder_color.r() + 0.587 * extruder_color.g() + 0.114 * extruder_color.b();
        ImGui::SameLine(button_offset + (button_size.x - label_size.x) / 2.f);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {10.0,15.0});
        if (gray * 255.f < 80.f)
            ImGui::TextColored(ImVec4(1.0f, 1.0f, 1.0f, 1.0f), "%s", item_text.c_str());
        else
            ImGui::TextColored(ImVec4(0.0f, 0.0f, 0.0f, 1.0f), "%s", item_text.c_str());

        ImGui::PopStyleVar();
        }
    }
    //ImGui::NewLine();
    ImGui::Dummy(ImVec2(0.0f, ImGui::GetFontSize() * 0.1));

    if (n_extruder_colors > 0) {
        int selected_filament = int(m_selected_extruder_idx) + 1;
        ImGui::AlignTextToFramePadding();
        m_imgui->text(_L("Selected filament"));
        ImGui::SameLine();
        ImGui::PushItemWidth(m_imgui->scaled(4.5f));
        if (ImGui::InputInt("##selected_filament", &selected_filament, 1, 10, ImGuiInputTextFlags_CharsDecimal)) {
            selected_filament = std::clamp(selected_filament, 1, int(n_extruder_colors));
            m_selected_extruder_idx = size_t(selected_filament - 1);
        }
        ImGui::SameLine();
        m_imgui->text(wxString::Format(_L("/ %d"), int(n_extruder_colors)));
        ImGui::Dummy(ImVec2(0.0f, ImGui::GetFontSize() * 0.1));
    }

    ImGui::Separator();
    m_imgui->text(m_desc.at("auto_paint_colors"));
    size_t auto_paint_color_count = 0;
    for (size_t display_idx = 0; display_idx < n_extruder_colors; ++display_idx) {
        const unsigned int filament_id = m_display_filament_ids[display_idx];
        if (filament_id == 0 || filament_id > m_auto_paint_filaments.size())
            continue;

        if (display_idx % max_filament_items_per_line != 0)
            ImGui::SameLine();
        bool              enabled        = m_auto_paint_filaments[filament_id - 1];
        const std::string checkbox_label = std::to_string(display_idx + 1) + "##auto_paint_filament_" + std::to_string(filament_id);
        if (ImGui::Checkbox(checkbox_label.c_str(), &enabled))
            m_auto_paint_filaments[filament_id - 1] = enabled;
        if (enabled)
            ++auto_paint_color_count;
    }

    ImGui::AlignTextToFramePadding();
    m_imgui->text(m_desc.at("auto_paint_boundary"));
    ImGui::SameLine(sliders_left_width);
    ImGui::PushItemWidth(sliders_width);
    m_imgui->bbl_slider_float_style("##auto_paint_boundary", &m_auto_paint_boundary_preference, 0.f, 100.f, "%.0f%%", 1.f, true);
    ImGui::SameLine(drag_left_width + sliders_left_width);
    ImGui::PushItemWidth(1.5f * slider_icon_width);
    ImGui::BBLDragFloat("##auto_paint_boundary_input", &m_auto_paint_boundary_preference, 1.f, 0.f, 100.f, "%.0f%%");
    m_auto_paint_boundary_preference = std::clamp(m_auto_paint_boundary_preference, 0.f, 100.f);

    m_imgui->disabled_begin(auto_paint_color_count < 2);
    if (m_imgui->button(m_desc.at("auto_paint")))
        auto_paint_model();
    m_imgui->disabled_end();
    if (ImGui::IsItemHovered())
        m_imgui->tooltip(auto_paint_color_count < 2 ? _L("Select at least two colors.") : m_desc.at("auto_paint_tooltip"),
                         max_tooltip_width);
    ImGui::Separator();

    ImGui::AlignTextToFramePadding();
    m_imgui->text(m_desc.at("speck_size"));
    ImGui::SameLine(sliders_left_width);
    ImGui::PushItemWidth(sliders_width);
    m_imgui->bbl_slider_float_style("##speck_max_area", &m_speck_max_area, SpeckAreaMin, SpeckAreaMax, "%.2f mm^2", 1.f, true);
    ImGui::SameLine(drag_left_width + sliders_left_width);
    ImGui::PushItemWidth(1.5f * slider_icon_width);
    ImGui::BBLDragFloat("##speck_max_area_input", &m_speck_max_area, 0.05f, 0.0f, 0.0f, "%.2f");
    m_speck_max_area = std::clamp(m_speck_max_area, SpeckAreaMin, SpeckAreaMax);

    ImGui::AlignTextToFramePadding();
    m_imgui->text(m_desc.at("speck_line_width"));
    ImGui::SameLine(sliders_left_width);
    ImGui::PushItemWidth(sliders_width);
    m_imgui->bbl_slider_float_style("##speck_max_width", &m_speck_max_width, 0.f, SpeckWidthMax, "%.2f mm", 1.f, true);
    ImGui::SameLine(drag_left_width + sliders_left_width);
    ImGui::PushItemWidth(1.5f * slider_icon_width);
    ImGui::BBLDragFloat("##speck_max_width_input", &m_speck_max_width, 0.05f, 0.0f, 0.0f, "%.2f");
    m_speck_max_width = std::clamp(m_speck_max_width, 0.f, SpeckWidthMax);
    m_imgui->bbl_checkbox(m_desc["speck_lines_selected_only"], m_speck_lines_selected_only);
    if (ImGui::IsItemHovered())
        m_imgui->tooltip(m_desc.at("speck_lines_selected_only_tooltip"), max_tooltip_width);

    ImGui::AlignTextToFramePadding();
    m_imgui->text(m_desc.at("speck_blend_radius"));
    ImGui::SameLine(sliders_left_width);
    ImGui::PushItemWidth(sliders_width);
    m_imgui->bbl_slider_float_style("##speck_blend_radius", &m_speck_blend_radius, SpeckRadiusMin, SpeckRadiusMax, "%.1f mm", 1.f, true);
    ImGui::SameLine(drag_left_width + sliders_left_width);
    ImGui::PushItemWidth(1.5f * slider_icon_width);
    ImGui::BBLDragFloat("##speck_blend_radius_input", &m_speck_blend_radius, 0.05f, 0.0f, 0.0f, "%.2f");
    m_speck_blend_radius = std::clamp(m_speck_blend_radius, SpeckRadiusMin, SpeckRadiusMax);

    if (m_imgui->button(m_desc.at("speck_remove")))
        remove_specks();
    if (ImGui::IsItemHovered())
        m_imgui->tooltip(m_desc.at("speck_tooltip"), max_tooltip_width);
    ImGui::Separator();

    ImGui::AlignTextToFramePadding();
    m_imgui->text(m_desc.at("smooth_radius"));
    ImGui::SameLine(sliders_left_width);
    ImGui::PushItemWidth(sliders_width);
    m_imgui->bbl_slider_float_style("##smooth_radius", &m_smooth_radius, SmoothRadiusMin, SmoothRadiusMax, "%.1f mm", 1.f, true);
    ImGui::SameLine(drag_left_width + sliders_left_width);
    ImGui::PushItemWidth(1.5f * slider_icon_width);
    ImGui::BBLDragFloat("##smooth_radius_input", &m_smooth_radius, 0.05f, 0.0f, 0.0f, "%.2f");
    m_smooth_radius = std::clamp(m_smooth_radius, SmoothRadiusMin, SmoothRadiusMax);

    if (m_imgui->button(m_desc.at("smooth_edges")))
        smooth_edges();
    if (ImGui::IsItemHovered())
        m_imgui->tooltip(m_desc.at("smooth_edges_tooltip"), max_tooltip_width);
    ImGui::Separator();

    m_imgui->text(m_desc.at("tool_type"));

    std::array<wchar_t, 9> tool_ids;
    tool_ids = {ImGui::CircleButtonIcon, ImGui::SphereButtonIcon, ImGui::TriangleButtonIcon, ImGui::PolygonButtonIcon, ImGui::HeightRangeIcon,
                ImGui::DeepHeightRangeIcon, ImGui::FillButtonIcon, ImGui::MagicFillButtonIcon, ImGui::GapFillIcon};
    std::array<wchar_t, 9> icons;
    if (m_is_dark_mode)
        icons = {ImGui::CircleButtonDarkIcon, ImGui::SphereButtonDarkIcon, ImGui::TriangleButtonDarkIcon, ImGui::PolygonButtonDarkIcon, ImGui::HeightRangeDarkIcon,
                 ImGui::DeepHeightRangeDarkIcon, ImGui::FillButtonDarkIcon, ImGui::MagicFillButtonDarkIcon, ImGui::GapFillDarkIcon};
    else
        icons = {ImGui::CircleButtonIcon, ImGui::SphereButtonIcon, ImGui::TriangleButtonIcon, ImGui::PolygonButtonIcon, ImGui::HeightRangeIcon,
                 ImGui::DeepHeightRangeIcon, ImGui::FillButtonIcon, ImGui::MagicFillButtonIcon, ImGui::GapFillIcon};
    std::array<wxString, 9> tool_tips = {_L("Circle"), _L("Sphere"), _L("Triangle"), _L("Polygon"), _L("Height Range"), m_desc.at("deep_height_range"),
                                         _L("Fill"), m_desc.at("tool_magic_fill"), _L("Gap Fill")};
    for (int i = 0; i < tool_ids.size(); i++) {
        std::string  str_label = std::string("");
        std::wstring btn_name  = icons[i] + boost::nowide::widen(str_label);

        if (i != 0) ImGui::SameLine((empty_button_width + m_imgui->scaled(1.75f)) * i + m_imgui->scaled(1.5f));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0);
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.f, 0.f, 0.f, 0.f));                     // ORCA Removes button background on dark mode
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, 1.f, 1.f, 1.f));                       // ORCA Fixes icon rendered without colors while using Light theme
        if (m_current_tool == tool_ids[i]) {
            ImGui::PushStyleColor(ImGuiCol_Button,          ImVec4(0.f, 0.59f, 0.53f, 0.25f));  // ORCA use orca color for selected tool / brush
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered,   ImVec4(0.f, 0.59f, 0.53f, 0.25f));  // ORCA use orca color for selected tool / brush
            ImGui::PushStyleColor(ImGuiCol_ButtonActive,    ImVec4(0.f, 0.59f, 0.53f, 0.30f));  // ORCA use orca color for selected tool / brush
            ImGui::PushStyleColor(ImGuiCol_Border,          ImGuiWrapper::COL_ORCA);            // ORCA use orca color for border on selected tool / brush
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 1.0);
        }
        bool btn_clicked = ImGui::Button(into_u8(btn_name).c_str());
        if (m_current_tool == tool_ids[i])
        {
            ImGui::PopStyleColor(4);
            ImGui::PopStyleVar(2);
        }
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(1);

        if (btn_clicked && m_current_tool != tool_ids[i]) {
            FinishPaintingInteraction();
            m_current_tool = tool_ids[i];
        }

        if (ImGui::IsItemHovered()) {
            const wxString &tooltip = tool_ids[i] == ImGui::MagicFillButtonIcon   ? m_desc.at("magic_fill_tooltip") :
                                      tool_ids[i] == ImGui::DeepHeightRangeIcon   ? m_desc.at("deep_height_range_tooltip") :
                                                                                    tool_tips[i];
            m_imgui->tooltip(tooltip, max_tooltip_width);
        }
    }

    ImGui::Dummy(ImVec2(0.0f, ImGui::GetFontSize() * 0.1));

    if (m_current_tool != old_tool)
        this->tool_changed(old_tool, m_current_tool);

    if (m_current_tool == ImGui::PolygonButtonIcon) {
        m_imgui->text(_L("Click corners. Double-click to paint. Esc or right-click to cancel."));
        if (!m_polygon_points.empty()) {
            ImDrawList* draw = ImGui::GetForegroundDrawList();
            const auto to_imgui = [](const Vec2d& p) { return ImVec2(float(p.x()), float(p.y())); };
            const ImU32 color = IM_COL32(255, 255, 255, 255);
            for (size_t i = 0; i < m_polygon_points.size(); ++i) {
                draw->AddCircleFilled(to_imgui(m_polygon_points[i]), 3.f, color);
                if (i > 0)
                    draw->AddLine(to_imgui(m_polygon_points[i - 1]), to_imgui(m_polygon_points[i]), color, 2.f);
            }
            const auto mouse = to_imgui(m_parent.get_local_mouse_position());
            draw->AddLine(to_imgui(m_polygon_points.back()), mouse, color, 2.f);
            if (m_polygon_points.size() >= 2)
                draw->AddLine(mouse, to_imgui(m_polygon_points.front()), color, 1.f);
        }
    }

    if (m_current_tool == ImGui::CircleButtonIcon || m_current_tool == ImGui::SphereButtonIcon) {
        if (m_current_tool == ImGui::CircleButtonIcon)
            m_cursor_type = TriangleSelector::CursorType::CIRCLE;
        else
             m_cursor_type = TriangleSelector::CursorType::SPHERE;
        m_tool_type = ToolType::BRUSH;

        ImGui::AlignTextToFramePadding();
        m_imgui->text(m_desc.at("cursor_size"));
        ImGui::SameLine(circle_max_width);
        ImGui::PushItemWidth(sliders_width);
        m_imgui->bbl_slider_float_style("##cursor_radius", &m_cursor_radius, CursorRadiusMin, CursorRadiusMax, "%.2f", 1.0f, true);
        ImGui::SameLine(drag_left_width + circle_max_width);
        ImGui::PushItemWidth(1.5 * slider_icon_width);
        ImGui::BBLDragFloat("##cursor_radius_input", &m_cursor_radius, 0.05f, 0.0f, 0.0f, "%.2f");

        ImGui::Separator();
        if (m_c->object_clipper()->get_position() == 0.f) {
            ImGui::AlignTextToFramePadding();
            m_imgui->text(m_desc.at("clipping_of_view"));
        }
        else {
            if (m_imgui->button(m_desc.at("reset_direction"))) {
                wxGetApp().CallAfter([this]() {
                    m_c->object_clipper()->set_position_by_ratio(-1., false);
                    });
            }
        }

        auto clp_dist = float(m_c->object_clipper()->get_position());
        ImGui::SameLine(circle_max_width);
        ImGui::PushItemWidth(sliders_width);
        bool slider_clp_dist = m_imgui->bbl_slider_float_style("##clp_dist", &clp_dist, 0.f, 1.f, "%.2f", 1.0f, true);
        ImGui::SameLine(drag_left_width + circle_max_width);
        ImGui::PushItemWidth(1.5 * slider_icon_width);
        bool b_clp_dist_input = ImGui::BBLDragFloat("##clp_dist_input", &clp_dist, 0.05f, 0.0f, 0.0f, "%.2f");

        if (slider_clp_dist || b_clp_dist_input) { m_c->object_clipper()->set_position_by_ratio(clp_dist, true); }

    } else if (m_current_tool == ImGui::TriangleButtonIcon) {
        m_cursor_type = TriangleSelector::CursorType::POINTER;
        m_tool_type   = ToolType::BRUSH;

        if (m_c->object_clipper()->get_position() == 0.f) {
            ImGui::AlignTextToFramePadding();
            m_imgui->text(m_desc.at("clipping_of_view"));
        }
        else {
            if (m_imgui->button(m_desc.at("reset_direction"))) {
                wxGetApp().CallAfter([this]() {
                    m_c->object_clipper()->set_position_by_ratio(-1., false);
                    });
            }
        }

        auto clp_dist = float(m_c->object_clipper()->get_position());
        ImGui::SameLine(clipping_slider_left);
        ImGui::PushItemWidth(sliders_width);
        bool slider_clp_dist = m_imgui->bbl_slider_float_style("##clp_dist", &clp_dist, 0.f, 1.f, "%.2f", 1.0f, true);
        ImGui::SameLine(drag_left_width + clipping_slider_left);
        ImGui::PushItemWidth(1.5 * slider_icon_width);
        bool b_clp_dist_input = ImGui::BBLDragFloat("##clp_dist_input", &clp_dist, 0.05f, 0.0f, 0.0f, "%.2f");

        if (slider_clp_dist || b_clp_dist_input) { m_c->object_clipper()->set_position_by_ratio(clp_dist, true); }

    } else if (m_current_tool == ImGui::FillButtonIcon) {
        m_cursor_type = TriangleSelector::CursorType::POINTER;
        if (m_imgui->bbl_checkbox(m_desc["edge_detection"], m_detect_geometry_edge))
            FinishPaintingInteraction();
        m_tool_type = ToolType::BUCKET_FILL;

        if (m_detect_geometry_edge) {
            ImGui::AlignTextToFramePadding();
            m_imgui->text(m_desc["smart_fill_angle"]);
            std::string format_str = std::string("%.f") + I18N::translate_utf8("°", "Face angle threshold,"
                                                                                    "placed after the number with no whitespace in between.");
            ImGui::SameLine(sliders_left_width);
            ImGui::PushItemWidth(sliders_width);
            if (m_imgui->bbl_slider_float_style("##smart_fill_angle", &m_smart_fill_angle, SmartFillAngleMin, SmartFillAngleMax, format_str.data(), 1.0f, true))
                FinishPaintingInteraction();
            ImGui::SameLine(drag_left_width + sliders_left_width);
            ImGui::PushItemWidth(1.5 * slider_icon_width);
            if (ImGui::BBLDragFloat("##smart_fill_angle_input", &m_smart_fill_angle, 0.05f, 0.0f, 0.0f, "%.2f"))
                FinishPaintingInteraction();
        } else {
            // set to negative value to disable edge detection
            m_smart_fill_angle = -1.f;
        }
        ImGui::Separator();
        if (m_c->object_clipper()->get_position() == 0.f) {
            ImGui::AlignTextToFramePadding();
            m_imgui->text(m_desc.at("clipping_of_view"));
        }
        else {
            if (m_imgui->button(m_desc.at("reset_direction"))) {
                wxGetApp().CallAfter([this]() {
                    m_c->object_clipper()->set_position_by_ratio(-1., false);
                    });
            }
        }

        auto clp_dist = float(m_c->object_clipper()->get_position());
        ImGui::SameLine(sliders_left_width);
        ImGui::PushItemWidth(sliders_width);
        bool slider_clp_dist = m_imgui->bbl_slider_float_style("##clp_dist", &clp_dist, 0.f, 1.f, "%.2f", 1.0f, true);
        ImGui::SameLine(drag_left_width + sliders_left_width);
        ImGui::PushItemWidth(1.5 * slider_icon_width);
        bool b_clp_dist_input = ImGui::BBLDragFloat("##clp_dist_input", &clp_dist, 0.05f, 0.0f, 0.0f, "%.2f");

        if (slider_clp_dist || b_clp_dist_input) { m_c->object_clipper()->set_position_by_ratio(clp_dist, true);}

    } else if (m_current_tool == ImGui::MagicFillButtonIcon) {
        m_tool_type   = ToolType::MAGIC_FILL;
        m_cursor_type = TriangleSelector::CursorType::POINTER;

        if (m_c->object_clipper()->get_position() == 0.f) {
            ImGui::AlignTextToFramePadding();
            m_imgui->text(m_desc.at("clipping_of_view"));
        } else if (m_imgui->button(m_desc.at("reset_direction"))) {
            wxGetApp().CallAfter([this]() { m_c->object_clipper()->set_position_by_ratio(-1., false); });
        }

        auto clp_dist = float(m_c->object_clipper()->get_position());
        ImGui::SameLine(clipping_slider_left);
        ImGui::PushItemWidth(sliders_width);
        bool slider_clp_dist = m_imgui->bbl_slider_float_style("##clp_dist", &clp_dist, 0.f, 1.f, "%.2f", 1.0f, true);
        ImGui::SameLine(drag_left_width + clipping_slider_left);
        ImGui::PushItemWidth(1.5 * slider_icon_width);
        bool b_clp_dist_input = ImGui::BBLDragFloat("##clp_dist_input", &clp_dist, 0.05f, 0.0f, 0.0f, "%.2f");

        if (slider_clp_dist || b_clp_dist_input)
            m_c->object_clipper()->set_position_by_ratio(clp_dist, true);
    } else if (m_current_tool == ImGui::HeightRangeIcon) {
        m_tool_type   = ToolType::BRUSH;
        m_cursor_type = TriangleSelector::CursorType::HEIGHT_RANGE;
        ImGui::AlignTextToFramePadding();
        m_imgui->text(m_desc["height_range"] + ":");
        ImGui::SameLine(height_max_width);
        ImGui::PushItemWidth(sliders_width);
        std::string format_str = std::string("%.2f") + I18N::translate_utf8("mm", "Heigh range," "Facet in [cursor z, cursor z + height] will be selected.");
        m_imgui->bbl_slider_float_style("##cursor_height", &m_cursor_height, CursorHeightMin, CursorHeightMax, format_str.data(), 1.0f, true);
        ImGui::SameLine(drag_left_width + height_max_width);
        ImGui::PushItemWidth(1.5 * slider_icon_width);
        ImGui::BBLDragFloat("##cursor_height_input", &m_cursor_height, 0.05f, 0.0f, 0.0f, "%.2f");

        ImGui::Separator();
        if (m_c->object_clipper()->get_position() == 0.f) {
            ImGui::AlignTextToFramePadding();
            m_imgui->text(m_desc.at("clipping_of_view"));
        }
        else {
            if (m_imgui->button(m_desc.at("reset_direction"))) {
                wxGetApp().CallAfter([this]() {
                    m_c->object_clipper()->set_position_by_ratio(-1., false);
                    });
            }
        }

        auto clp_dist = float(m_c->object_clipper()->get_position());
        ImGui::SameLine(height_max_width);
        ImGui::PushItemWidth(sliders_width);
        bool slider_clp_dist = m_imgui->bbl_slider_float_style("##clp_dist", &clp_dist, 0.f, 1.f, "%.2f", 1.0f, true);
        ImGui::SameLine(drag_left_width + height_max_width);
        ImGui::PushItemWidth(1.5 * slider_icon_width);
        bool b_clp_dist_input = ImGui::BBLDragFloat("##clp_dist_input", &clp_dist, 0.05f, 0.0f, 0.0f, "%.2f");

        if (slider_clp_dist || b_clp_dist_input) { m_c->object_clipper()->set_position_by_ratio(clp_dist, true); }
    }
    else if (m_current_tool == ImGui::DeepHeightRangeIcon) {
        // Same band as the height range tool, but it reaches every facet in the band: see TriangleSelector::HeightRange.
        m_tool_type   = ToolType::BRUSH;
        m_cursor_type = TriangleSelector::CursorType::HEIGHT_RANGE_DEEP;
        ImGui::AlignTextToFramePadding();
        m_imgui->text(m_desc["height_range"] + ":");
        ImGui::SameLine(height_max_width);
        ImGui::PushItemWidth(sliders_width);
        std::string format_str = std::string("%.2f") + I18N::translate_utf8("mm", "Heigh range," "Facet in [cursor z, cursor z + height] will be selected.");
        m_imgui->bbl_slider_float_style("##deep_cursor_height", &m_deep_height, DeepHeightMin, DeepHeightMax, format_str.data(), 1.0f, true);
        ImGui::SameLine(drag_left_width + height_max_width);
        ImGui::PushItemWidth(1.5 * slider_icon_width);
        ImGui::BBLDragFloat("##deep_cursor_height_input", &m_deep_height, 0.05f, 0.0f, 0.0f, "%.2f");
        m_deep_height = std::clamp(m_deep_height, DeepHeightMin, DeepHeightMax);

        // The band ignores the clipping plane, but sectioning the view is still the way to watch what happens inside.
        ImGui::Separator();
        if (m_c->object_clipper()->get_position() == 0.f) {
            ImGui::AlignTextToFramePadding();
            m_imgui->text(m_desc.at("clipping_of_view"));
        } else if (m_imgui->button(m_desc.at("reset_direction"))) {
            wxGetApp().CallAfter([this]() { m_c->object_clipper()->set_position_by_ratio(-1., false); });
        }

        auto clp_dist = float(m_c->object_clipper()->get_position());
        ImGui::SameLine(height_max_width);
        ImGui::PushItemWidth(sliders_width);
        bool slider_clp_dist = m_imgui->bbl_slider_float_style("##clp_dist", &clp_dist, 0.f, 1.f, "%.2f", 1.0f, true);
        ImGui::SameLine(drag_left_width + height_max_width);
        ImGui::PushItemWidth(1.5 * slider_icon_width);
        bool b_clp_dist_input = ImGui::BBLDragFloat("##clp_dist_input", &clp_dist, 0.05f, 0.0f, 0.0f, "%.2f");

        if (slider_clp_dist || b_clp_dist_input)
            m_c->object_clipper()->set_position_by_ratio(clp_dist, true);
    }
    else if (m_current_tool == ImGui::GapFillIcon) {
        m_tool_type = ToolType::GAP_FILL;
        m_cursor_type = TriangleSelector::CursorType::POINTER;
        ImGui::AlignTextToFramePadding();
        m_imgui->text(m_desc["gap_area"] + ":");
        ImGui::SameLine(gap_area_slider_left);
        ImGui::PushItemWidth(sliders_width);
        std::string format_str = std::string("%.2f") + I18N::translate_utf8("", "Triangle patch area threshold,""triangle patch will be merged to neighbor if its area is less than threshold");
        m_imgui->bbl_slider_float_style("##gap_area", &TriangleSelectorPatch::gap_area, TriangleSelectorPatch::GapAreaMin, TriangleSelectorPatch::GapAreaMax, format_str.data(), 1.0f, true);
        ImGui::SameLine(drag_left_width + gap_area_slider_left);
        ImGui::PushItemWidth(1.5 * slider_icon_width);
        ImGui::BBLDragFloat("##gap_area_input", &TriangleSelectorPatch::gap_area, 0.05f, 0.0f, 0.0f, "%.2f");
    }

    ImGui::Separator();
    if(m_imgui->bbl_checkbox(_L("Vertical"), m_vertical_only)){
        if(m_vertical_only){
            m_horizontal_only = false;
        }
    }
    if(m_imgui->bbl_checkbox(_L("Horizontal"), m_horizontal_only)){
        if(m_horizontal_only){
            m_vertical_only = false;
        }
    }

    ImGui::Separator();

    // Replace-only painting: every tool recolors just one existing filament, leaving the rest of
    // the painted area alone. Combined with the height range tool this swaps a color inside a band.
    m_imgui->bbl_checkbox(m_desc.at("replace_only"), m_replace_only);
    if (ImGui::IsItemHovered())
        m_imgui->tooltip(m_desc.at("replace_only_tooltip"), max_tooltip_width);

    if (m_replace_only && n_extruder_colors > 0) {
        m_replace_source_idx = std::min(m_replace_source_idx, n_extruder_colors - 1);

        int source_filament = int(m_replace_source_idx) + 1;
        ImGui::AlignTextToFramePadding();
        m_imgui->text(m_desc.at("replace_source"));
        ImGui::SameLine();
        ImGui::PushItemWidth(m_imgui->scaled(4.5f));
        if (ImGui::InputInt("##replace_source_filament", &source_filament, 1, 10, ImGuiInputTextFlags_CharsDecimal)) {
            source_filament      = std::clamp(source_filament, 1, int(n_extruder_colors));
            m_replace_source_idx = size_t(source_filament - 1);
        }

        // Swatch of the filament being replaced, so its number is not the only cue.
        const unsigned int replace_filament_id = m_display_filament_ids[m_replace_source_idx];
        if (replace_filament_id >= 1 && replace_filament_id <= m_extruders_colors.size()) {
            ImGui::SameLine();
            const ImGuiColorEditFlags swatch_flags = ImGuiColorEditFlags_NoAlpha | ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel |
                                                     ImGuiColorEditFlags_NoPicker | ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoBorder;
            ImGui::ColorButton("##replace_source_color", ImGuiWrapper::to_ImVec4(m_extruders_colors[replace_filament_id - 1]), swatch_flags,
                               ImVec2(max_filament_label_size.x + m_imgui->scaled(0.5f), 0.f));
        }
    }

    ImGui::Separator();


    if (m_imgui->button(m_desc.at("perform_remap"))) {
        m_show_filament_remap_ui = !m_show_filament_remap_ui;
        if (m_show_filament_remap_ui) {
            // reset remap to identity on opening
            m_extruder_remap.resize(m_display_filament_ids.size());
            for (size_t i = 0; i < m_extruder_remap.size(); ++i)
                m_extruder_remap[i] = i;
        }
    }
    
    // Render filament swap UI if enabled
    if (m_show_filament_remap_ui) {
        ImGui::Separator();
        render_filament_remap_ui(window_width, max_tooltip_width);
    }
    ImGui::Separator();

    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6.0f, 10.0f));
    float get_cur_y = ImGui::GetContentRegionMax().y + ImGui::GetFrameHeight() + y;
    show_tooltip_information(caption_max, x, get_cur_y);

    float f_scale =m_parent.get_gizmos_manager().get_layout_scale();
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f, 4.0f * f_scale));

    ImGui::SameLine();

    if (m_current_tool == ImGui::GapFillIcon) {
        if (m_imgui->button(m_desc.at("perform"))) {
            Plater::TakeSnapshot snapshot(wxGetApp().plater(), "Gap fill", UndoRedo::SnapshotType::GizmoAction);

            for (int i = 0; i < m_triangle_selectors.size(); i++) {
                TriangleSelectorPatch* ts_mm = dynamic_cast<TriangleSelectorPatch*>(m_triangle_selectors[i].get());
                if (!ts_mm) continue;
                ts_mm->update_selector_triangles();
                ts_mm->request_update_render_data(true);
            }
            update_model_object();
            m_parent.set_as_dirty();
        }

        ImGui::SameLine();
    }

    if (m_imgui->button(m_desc.at("remove_all"))) {
        Plater::TakeSnapshot snapshot(wxGetApp().plater(), "Reset selection", UndoRedo::SnapshotType::GizmoAction);
        ModelObject *        mo  = m_c->selection_info()->model_object();
        int                  idx = -1;
        for (ModelVolume *mv : mo->volumes)
            if (mv->is_model_part()) {
                ++idx;
                m_triangle_selectors[idx]->reset();
                m_triangle_selectors[idx]->request_update_render_data(true);
            }

        update_model_object();
        m_parent.set_as_dirty();
    }
    ImGui::PopStyleVar(2);
    GizmoImguiEnd();

    // BBS
    ImGuiWrapper::pop_toolbar_style();

    // Drawn after the toolbar style is popped so the presence overlay uses
    // default ImGui styling instead of inheriting the gizmo panel's.
    render_collab_overlay();
}

void GLGizmoMmuSegmentation::auto_paint_model()
{
    ModelObject* model_object = m_c->selection_info()->model_object();
    if (model_object == nullptr)
        return;

    std::vector<unsigned int> filament_ids;
    const size_t              display_count = std::min(EXTRUDERS_LIMIT, m_display_filament_ids.size());
    filament_ids.reserve(display_count);
    for (size_t display_idx = 0; display_idx < display_count; ++display_idx) {
        const unsigned int filament_id = m_display_filament_ids[display_idx];
        if (filament_id >= 1 && filament_id <= m_auto_paint_filaments.size() && m_auto_paint_filaments[filament_id - 1])
            filament_ids.push_back(filament_id);
    }
    if (filament_ids.size() < 2)
        return;

    indexed_triangle_set combined_mesh;
    std::vector<size_t>  face_offsets;
    std::vector<size_t>  face_counts;
    face_offsets.reserve(m_triangle_selectors.size());
    face_counts.reserve(m_triangle_selectors.size());

    for (const ModelVolume* volume : model_object->volumes) {
        if (!volume->is_model_part())
            continue;

        TriangleMesh transformed_mesh = volume->mesh();
        transformed_mesh.transform(volume->get_matrix());
        face_offsets.push_back(combined_mesh.indices.size());
        face_counts.push_back(transformed_mesh.its.indices.size());
        its_merge(combined_mesh, transformed_mesh.its);
    }

    if (combined_mesh.indices.empty() || face_counts.size() != m_triangle_selectors.size())
        return;
    const size_t combined_face_count = combined_mesh.indices.size();

    AutoPaint::SegmentationOptions options;
    options.target_regions      = filament_ids.size();
    options.boundary_preference = m_auto_paint_boundary_preference / 100.f;

    struct ProgressState
    {
        std::atomic<int>                          percent{0};
        std::atomic<AutoPaint::SegmentationStage> stage{AutoPaint::SegmentationStage::PreparingGeometry};
        std::atomic_bool                          cancel_requested{false};
    };
    const auto progress_state = std::make_shared<ProgressState>();
    options.progress_callback = [progress_state](AutoPaint::SegmentationStage stage, int percent) {
        progress_state->stage.store(stage, std::memory_order_relaxed);
        progress_state->percent.store(percent, std::memory_order_relaxed);
        return !progress_state->cancel_requested.load(std::memory_order_relaxed);
    };

    std::future<AutoPaint::SegmentationResult> segmentation_future =
        std::async(std::launch::async, [mesh = std::move(combined_mesh), options = std::move(options)]() mutable {
            return AutoPaint::segment_by_geometry(mesh, options);
        });

    ProgressDialog progress_dialog(_L("Automatic color painting"), auto_paint_progress_message(AutoPaint::SegmentationStage::PreparingGeometry),
                                   100, find_toplevel_parent(wxGetApp().plater()),
                                   wxPD_AUTO_HIDE | wxPD_APP_MODAL | wxPD_CAN_ABORT | wxPD_ELAPSED_TIME | wxPD_REMAINING_TIME);
    bool cancel_requested = false;
    while (segmentation_future.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
        if (cancel_requested) {
            progress_dialog.Update(progress_state->percent.load(std::memory_order_relaxed));
            continue;
        }
        const int                          percent = progress_state->percent.load(std::memory_order_relaxed);
        const AutoPaint::SegmentationStage stage   = progress_state->stage.load(std::memory_order_relaxed);
        if (!progress_dialog.Update(percent, auto_paint_progress_message(stage))) {
            cancel_requested = true;
            progress_state->cancel_requested.store(true, std::memory_order_relaxed);
        }
    }

    AutoPaint::SegmentationResult segmentation;
    try {
        segmentation = segmentation_future.get();
    } catch (const std::exception& error) {
        BOOST_LOG_TRIVIAL(error) << "Automatic color painting failed: " << error.what();
        if (cancel_requested)
            return;
        progress_dialog.Update(100, _L("Automatic painting failed."));
        show_error(nullptr, _L("Automatic painting failed. The model was not changed."));
        return;
    } catch (...) {
        BOOST_LOG_TRIVIAL(error) << "Automatic color painting failed with an unknown error";
        if (cancel_requested)
            return;
        progress_dialog.Update(100, _L("Automatic painting failed."));
        show_error(nullptr, _L("Automatic painting failed. The model was not changed."));
        return;
    }

    if (cancel_requested)
        return;
    progress_dialog.Update(100, auto_paint_progress_message(AutoPaint::SegmentationStage::Complete));
    if (segmentation.face_regions.size() != combined_face_count || segmentation.region_count() == 0)
        return;

    Plater::TakeSnapshot snapshot(wxGetApp().plater(), _u8L("Automatic color painting"), UndoRedo::SnapshotType::GizmoAction);
    for (size_t volume_idx = 0; volume_idx < m_triangle_selectors.size(); ++volume_idx) {
        TriangleSelectorGUI& selector = *m_triangle_selectors[volume_idx];
        selector.reset();
        for (size_t face_idx = 0; face_idx < face_counts[volume_idx]; ++face_idx) {
            const size_t combined_face_idx = face_offsets[volume_idx] + face_idx;
            const size_t region_idx        = segmentation.face_regions[combined_face_idx];
            const size_t palette_idx       = region_idx < segmentation.region_palette.size() ? segmentation.region_palette[region_idx] :
                                                                                               region_idx % filament_ids.size();
            selector.set_facet(static_cast<int>(face_idx), static_cast<EnforcerBlockerType>(filament_ids[palette_idx]));
        }
        selector.request_update_render_data(true);
    }

    update_model_object();
    m_parent.set_as_dirty();
}

void GLGizmoMmuSegmentation::smooth_edges()
{
    ModelObject* model_object = m_c->selection_info()->model_object();
    if (model_object == nullptr)
        return;
    const int instance_idx = m_parent.get_selection().get_instance_idx();
    if (instance_idx < 0 || instance_idx >= int(model_object->instances.size()))
        return;
    const Transform3d instance_trafo = model_object->instances[instance_idx]->get_transformation().get_matrix_no_offset();

    // The selectors only reach the model object in update_model_object(), so the undo snapshot can wait until something changed.
    wxBusyCursor busy;
    int          changed      = 0;
    size_t       selector_idx = 0;
    for (const ModelVolume* volume : model_object->volumes) {
        if (!volume->is_model_part())
            continue;
        if (selector_idx >= m_triangle_selectors.size())
            break;
        TriangleSelectorGUI& selector = *m_triangle_selectors[selector_idx++];
        changed += selector.smooth_boundaries(m_smooth_radius, instance_trafo * volume->get_matrix_no_offset());
        selector.request_update_render_data(true);
    }

    if (changed == 0) {
        wxGetApp().plater()->get_notification_manager()->push_notification(_L("No jagged edges found.").ToStdString());
        return;
    }

    Plater::TakeSnapshot snapshot(wxGetApp().plater(), _u8L("Smooth color edges"), UndoRedo::SnapshotType::GizmoAction);
    update_model_object();
    m_parent.set_as_dirty();
    wxGetApp().plater()->get_notification_manager()->push_notification(_L("Color edges smoothed.").ToStdString());
}

void GLGizmoMmuSegmentation::remove_specks()
{
    ModelObject* model_object = m_c->selection_info()->model_object();
    if (model_object == nullptr)
        return;
    const int instance_idx = m_parent.get_selection().get_instance_idx();
    if (instance_idx < 0 || instance_idx >= int(model_object->instances.size()))
        return;
    const Transform3d instance_trafo = model_object->instances[instance_idx]->get_transformation().get_matrix_no_offset();

    // The selectors only reach the model object in update_model_object(), so the undo snapshot can wait until something changed.
    int    repainted    = 0;
    size_t selector_idx = 0;
    for (const ModelVolume* volume : model_object->volumes) {
        if (!volume->is_model_part())
            continue;
        if (selector_idx >= m_triangle_selectors.size())
            break;
        TriangleSelectorGUI& selector = *m_triangle_selectors[selector_idx++];
        const int            volume_repainted = selector.remove_small_regions(m_speck_max_area, m_speck_max_width, m_speck_blend_radius, instance_trafo * volume->get_matrix_no_offset(),
                                                                                   m_speck_lines_selected_only ? int(get_left_button_state_type()) : -1);
        if (volume_repainted > 0)
            selector.request_update_render_data(true);
        repainted += volume_repainted;
    }

    if (repainted == 0) {
        wxGetApp().plater()->get_notification_manager()->push_notification(_L("No specks found.").ToStdString());
        return;
    }

    Plater::TakeSnapshot snapshot(wxGetApp().plater(), _u8L("Remove color specks"), UndoRedo::SnapshotType::GizmoAction);
    update_model_object();
    m_parent.set_as_dirty();
    wxGetApp().plater()->get_notification_manager()->push_notification(
        GUI::format(_u8L("Merged %1% speck(s) and thin line(s) into the surrounding color."), repainted));
}

void GLGizmoMmuSegmentation::update_model_object()
{
    bool updated = false;
    ModelObject* mo = m_c->selection_info()->model_object();
    int idx = -1;
    for (ModelVolume* mv : mo->volumes) {
        if (! mv->is_model_part())
            continue;
        ++idx;
        updated |= mv->mmu_segmentation_facets.set(*m_triangle_selectors[idx].get());
    }

    if (updated) {
        const size_t num_physical = static_cast<size_t>(std::max(wxGetApp().filaments_cnt(), 0));
        size_t       num_total    = num_physical;
        if (wxGetApp().preset_bundle != nullptr)
            num_total = wxGetApp().preset_bundle->mixed_filaments.total_filaments(num_physical);

        size_t max_used_state = 0;
        for (const ModelVolume *mv : mo->volumes) {
            if (!mv->is_model_part())
                continue;
            const auto &used_states = mv->mmu_segmentation_facets.get_data().used_states;
            for (size_t state_idx = static_cast<size_t>(EnforcerBlockerType::Extruder1); state_idx < used_states.size(); ++state_idx) {
                if (used_states[state_idx])
                    max_used_state = std::max(max_used_state, state_idx);
            }
        }

        if (max_used_state > num_physical) {
            BOOST_LOG_TRIVIAL(warning) << "GLGizmoMmuSegmentation::update_model_object painted virtual extruder state detected"
                                       << " max_used_state=" << max_used_state
                                       << " physical_filaments=" << num_physical
                                       << " total_filaments=" << num_total;
        }

        const ModelObjectPtrs &mos = wxGetApp().model().objects;
        size_t obj_idx = std::find(mos.begin(), mos.end(), mo) - mos.begin();
        wxGetApp().obj_list()->update_info_items(obj_idx);
        wxGetApp().plater()->get_partplate_list().notify_instance_update(obj_idx, 0);
        m_parent.post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
        wxGetApp().plater()->notify_filament_usage_changed();

        // Broadcast the changed paint state to collaboration peers. This also
        // covers non-stroke updates such as the "reset selection" button.
        if (Collab::CollabSession *collab = Collab::CollabSessionManager::get(); collab != nullptr)
            collab->sync_paint_state();
    }
}

void GLGizmoMmuSegmentation::collab_update_volume(int vol_idx, const TriangleSelector::TriangleSplittingData &data)
{
    if (vol_idx < 0 || vol_idx >= int(m_triangle_selectors.size()))
        return;
    const EnforcerBlockerType max_ebt = (EnforcerBlockerType) std::min(m_extruders_colors.size(), (size_t) EnforcerBlockerType::ExtruderMax);
    const bool in_place = m_triangle_selectors[vol_idx]->restore(data, max_ebt);
    m_triangle_selectors[vol_idx]->request_update_render_data(true, !in_place);
    m_applied_seed_fill_revisions.clear();
    m_parent.set_as_dirty();
}

bool GLGizmoMmuSegmentation::restore_model_triangle_selectors()
{
    const ModelObject *mo = m_c->selection_info()->model_object();
    if (mo == nullptr || m_extruders_colors.empty() || m_triangle_selectors.empty() || m_selector_sources.size() != m_triangle_selectors.size())
        return false;

    std::vector<const ModelVolume*> volumes;
    for (const ModelVolume *mv : mo->volumes)
        if (mv->is_model_part())
            volumes.emplace_back(mv);
    if (volumes.size() != m_triangle_selectors.size())
        return false;
    for (size_t i = 0; i < volumes.size(); ++i) {
        const auto *selector = dynamic_cast<const TriangleSelectorPatch*>(m_triangle_selectors[i].get());
        if (selector == nullptr || selector->get_filter_state() || volumes[i]->id() != m_selector_sources[i].volume_id || volumes[i]->mesh_ptr() != m_selector_sources[i].mesh)
            return false;
    }

    ResetPaintingStroke();
    const EnforcerBlockerType max_ebt = (EnforcerBlockerType)std::min(m_extruders_colors.size(), (size_t)EnforcerBlockerType::ExtruderMax);
    m_volumes_extruder_idxs.clear();
    for (size_t i = 0; i < volumes.size(); ++i) {
        const bool in_place = m_triangle_selectors[i]->restore(volumes[i]->mmu_segmentation_facets.get_data(), max_ebt);
        m_triangle_selectors[i]->request_update_render_data(true, !in_place);
        m_volumes_extruder_idxs.push_back(volumes[i]->extruder_id());
    }
    // The filament of a volume, which colors its unpainted triangles, may have changed.
    update_triangle_selectors_colors();
    // The highlight of the fill tools was cleared.
    m_seed_fill_last_mesh_id = -1;
    m_applied_seed_fill_revisions.clear();
    m_parent.set_as_dirty();
    return true;
}

void GLGizmoMmuSegmentation::init_model_triangle_selectors()
{
    const ModelObject *mo = m_c->selection_info()->model_object();
    // Model data replaces these selectors, so drop the active stroke instead of writing it back.
    ResetPaintingStroke();
    DetachTriangleSelectorGlResources();
    m_triangle_selectors.clear();
    m_selector_sources.clear();
    m_volumes_extruder_idxs.clear();

    // Don't continue when extruders colors are not initialized
    if(m_extruders_colors.empty())
        return;

    // BBS: Don't continue when model object is null
    if (mo == nullptr)
        return;

    std::vector<const ModelVolume*> parts;
    for (const ModelVolume *mv : mo->volumes)
        if (mv->is_model_part()) {
            parts.push_back(mv);
            m_volumes_extruder_idxs.push_back(mv->extruder_id());
            m_selector_sources.push_back({ mv->id(), mv->mesh_ptr() });
        }

    // Reading in the painting of a dense mesh takes a while, so do it for all parts of the object in parallel.
    const EnforcerBlockerType max_ebt = (EnforcerBlockerType)std::min(m_extruders_colors.size(), (size_t)EnforcerBlockerType::ExtruderMax);
    m_triangle_selectors.resize(parts.size());
    tbb::parallel_for(size_t(0), parts.size(), [&](size_t part_idx) {
        const ModelVolume *mv = parts[part_idx];
        int extruder_idx = (mv->extruder_id() > 0) ? mv->extruder_id() - 1 : 0;
        extruder_idx = std::min(extruder_idx, int(m_extruders_colors.size()) - 1);
        std::vector<ColorRGBA> ebt_colors;
        ebt_colors.push_back(m_extruders_colors[size_t(extruder_idx)]);
        ebt_colors.insert(ebt_colors.end(), m_extruders_colors.begin(), m_extruders_colors.end());

        // This mesh does not account for the possible Z up SLA offset.
        auto selector = std::make_unique<TriangleSelectorPatch>(mv->mesh(), ebt_colors, 0.2, true);
        // Reset of TriangleSelector is done inside TriangleSelectorMmGUI's constructor, so we don't need it to perform it again in deserialize().
        selector->deserialize(mv->mmu_segmentation_facets.get_data(), false, max_ebt);
        selector->request_update_render_data();
        selector->set_wireframe_needed(true);
        m_triangle_selectors[part_idx] = std::move(selector);
    });
}

void GLGizmoMmuSegmentation::update_triangle_selectors_colors()
{
    if (m_extruders_colors.empty())
        return;
    for (int i = 0; i < m_triangle_selectors.size(); i++) {
        TriangleSelectorPatch* selector = dynamic_cast<TriangleSelectorPatch*>(m_triangle_selectors[i].get());
        if (!selector) continue;
        int extruder_idx = m_volumes_extruder_idxs[i];
        int extruder_color_idx = std::max(0, extruder_idx - 1);
        extruder_color_idx = std::min(extruder_color_idx, int(m_extruders_colors.size()) - 1);
        std::vector<ColorRGBA> ebt_colors;
        ebt_colors.push_back(m_extruders_colors[extruder_color_idx]);
        ebt_colors.insert(ebt_colors.end(), m_extruders_colors.begin(), m_extruders_colors.end());
        selector->set_ebt_colors(ebt_colors);
    }
}

void GLGizmoMmuSegmentation::update_from_model_object(bool first_update)
{
    wxBusyCursor wait;

    // Extruder colors need to be reloaded before calling init_model_triangle_selectors to render painted triangles
    // using colors from loaded 3MF and not from printer profile in Slicer.
    const std::vector<ColorRGBA> current_extruder_colors = get_extruders_colors();
    if (int prev_extruders_count = int(m_extruders_colors.size());
        prev_extruders_count != int(current_extruder_colors.size()) || current_extruder_colors != m_extruders_colors)
        this->init_extruders_data(current_extruder_colors);
    // Orca: undo and redo usually change the painting of the same volumes, so there is no need to start over.
    else if (this->restore_model_triangle_selectors())
        return;

    this->init_model_triangle_selectors();
}

void GLGizmoMmuSegmentation::tool_changed(wchar_t old_tool, wchar_t new_tool)
{
    m_polygon_points.clear();
    const bool pointerPreviewEnabled = new_tool == ImGui::TriangleButtonIcon;
    for (const std::unique_ptr<TriangleSelectorGUI>& triangleSelector : m_triangle_selectors)
        triangleSelector->SetPointerPreviewEnabled(pointerPreviewEnabled);

    if ((old_tool == ImGui::GapFillIcon && new_tool == ImGui::GapFillIcon) ||
        (old_tool != ImGui::GapFillIcon && new_tool != ImGui::GapFillIcon))
        return;

    for (auto& selector_ptr : m_triangle_selectors) {
        TriangleSelectorPatch* tsp = dynamic_cast<TriangleSelectorPatch*>(selector_ptr.get());
        if (!tsp) continue;
        tsp->set_filter_state(new_tool == ImGui::GapFillIcon);
    }
}

PainterGizmoType GLGizmoMmuSegmentation::get_painter_type() const
{
    return PainterGizmoType::MM_SEGMENTATION;
}

std::vector<EnforcerBlockerType> GLGizmoMmuSegmentation::get_replace_filter_states(int mesh_idx) const
{
    if (!m_replace_only || m_replace_source_idx >= m_display_filament_ids.size())
        return {};

    const unsigned int source_filament_id = m_display_filament_ids[m_replace_source_idx];
    if (source_filament_id == 0)
        return {};

    std::vector<EnforcerBlockerType> states{EnforcerBlockerType(source_filament_id)};

    // Triangles that were never painted hold the NONE state but are displayed in the color of the
    // volume's own filament, so they have to count as that filament to match what the user sees.
    if (mesh_idx >= 0 && mesh_idx < int(m_volumes_extruder_idxs.size()) && m_volumes_extruder_idxs[mesh_idx] == int(source_filament_id))
        states.push_back(EnforcerBlockerType::NONE);

    return states;
}

// BBS
ColorRGBA GLGizmoMmuSegmentation::get_cursor_hover_color() const
{
    if (m_selected_extruder_idx < m_display_filament_ids.size()) {
        const unsigned int actual_filament_id = m_display_filament_ids[m_selected_extruder_idx];
        if (actual_filament_id >= 1 && actual_filament_id <= m_extruders_colors.size())
            return m_extruders_colors[actual_filament_id - 1];
    }
    return m_extruders_colors.empty() ? ColorRGBA() : m_extruders_colors[0];
}

void GLGizmoMmuSegmentation::on_set_state()
{
    m_polygon_points.clear();
    GLGizmoPainterBase::on_set_state();

    if (get_state() == Off) {
        ModelObject* mo = m_c->selection_info()->model_object();
        if (mo) Slic3r::save_object_mesh(*mo);
        m_parent.post_event(SimpleEvent(EVT_GLCANVAS_FORCE_UPDATE));
    }
}

wxString GLGizmoMmuSegmentation::handle_snapshot_action_name(bool shift_down, GLGizmoPainterBase::Button button_down) const
{
    wxString action_name;
    if (shift_down)
        action_name = _L("Remove painted color");
    else {
        action_name        = GUI::format(_L("Painted using: Filament %1%"), m_selected_extruder_idx + 1);
    }
    return action_name;
}

void GLMmSegmentationGizmo3DScene::release_geometry() {
    if (this->vertices_VBO_id) {
        glsafe(::glDeleteBuffers(1, &this->vertices_VBO_id));
        this->vertices_VBO_id = 0;
    }
    for(auto &triangle_indices_VBO_id : triangle_indices_VBO_ids) {
        glsafe(::glDeleteBuffers(1, &triangle_indices_VBO_id));
        triangle_indices_VBO_id = 0;
    }

    this->clear();
}

void GLMmSegmentationGizmo3DScene::render(size_t triangle_indices_idx) const
{
    assert(triangle_indices_idx < this->triangle_indices_VBO_ids.size());
    assert(this->triangle_patches.size() == this->triangle_indices_VBO_ids.size());
    assert(this->vertices_VBO_id != 0);
    assert(this->triangle_indices_VBO_ids[triangle_indices_idx] != 0);

    GLShaderProgram* shader = wxGetApp().get_current_shader();
    if (shader == nullptr)
        return;

    // the following binding is needed to set the vertex attributes
    glsafe(::glBindBuffer(GL_ARRAY_BUFFER, this->vertices_VBO_id));
    const GLint position_id = shader->get_attrib_location("v_position");
    if (position_id != -1) {
        glsafe(::glVertexAttribPointer(position_id, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (GLvoid*)0));
        glsafe(::glEnableVertexAttribArray(position_id));
    }

    // Render using the Vertex Buffer Objects.
    if (this->triangle_indices_VBO_ids[triangle_indices_idx] != 0 &&
        this->triangle_indices_sizes[triangle_indices_idx] > 0) {
        glsafe(::glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, this->triangle_indices_VBO_ids[triangle_indices_idx]));
        glsafe(::glDrawElements(GL_TRIANGLES, GLsizei(this->triangle_indices_sizes[triangle_indices_idx]), GL_UNSIGNED_INT, nullptr));
        glsafe(::glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0));
    }

    if (position_id != -1)
        glsafe(::glDisableVertexAttribArray(position_id));

    glsafe(::glBindBuffer(GL_ARRAY_BUFFER, 0));
}

void GLMmSegmentationGizmo3DScene::finalize_vertices()
{
    assert(this->vertices_VBO_id == 0);
    if (!this->vertices.empty()) {
        glsafe(::glGenBuffers(1, &this->vertices_VBO_id));
        glsafe(::glBindBuffer(GL_ARRAY_BUFFER, this->vertices_VBO_id));
        glsafe(::glBufferData(GL_ARRAY_BUFFER, this->vertices.size() * sizeof(float), this->vertices.data(), GL_STATIC_DRAW));
        glsafe(::glBindBuffer(GL_ARRAY_BUFFER, 0));
        this->vertices.clear();
    }
}

void GLMmSegmentationGizmo3DScene::finalize_triangle_indices()
{
    triangle_indices_VBO_ids.resize(this->triangle_patches.size());
    triangle_indices_sizes.resize(this->triangle_patches.size());
    assert(std::all_of(triangle_indices_VBO_ids.cbegin(), triangle_indices_VBO_ids.cend(), [](const auto &ti_VBO_id) { return ti_VBO_id == 0; }));

    for (size_t buffer_idx = 0; buffer_idx < this->triangle_patches.size(); ++buffer_idx) {
        std::vector<int>& triangle_indices = this->triangle_patches[buffer_idx].triangle_indices;
        triangle_indices_sizes[buffer_idx] = triangle_indices.size();
        if (!triangle_indices.empty()) {
            glsafe(::glGenBuffers(1, &this->triangle_indices_VBO_ids[buffer_idx]));
            glsafe(::glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, this->triangle_indices_VBO_ids[buffer_idx]));
            glsafe(::glBufferData(GL_ELEMENT_ARRAY_BUFFER, triangle_indices.size() * sizeof(int), triangle_indices.data(), GL_STATIC_DRAW));
            glsafe(::glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0));
            triangle_indices.clear();
        }
    }
}

void GLGizmoMmuSegmentation::render_filament_remap_ui(float window_width, float max_tooltip_width)
{
    m_imgui->text(_L("Apply to"));
    if (ImGui::RadioButton(_u8L("Selected object").c_str(), !m_remap_entire_plate))
        m_remap_entire_plate = false;
    if (ImGui::RadioButton(_u8L("Entire plate").c_str(), m_remap_entire_plate))
        m_remap_entire_plate = true;
    if (ImGui::IsItemHovered())
        m_imgui->tooltip(_L("Remap all color painting on objects on the current plate. Painting is shared by all instances of an object, "
                            "including copies on other plates. Unpainted surfaces keep their assigned filament."),
                         max_tooltip_width);
    ImGui::Separator();

    size_t n_extr = std::min((size_t)EnforcerBlockerType::ExtruderMax, m_display_filament_ids.size());

    const std::string max_label = std::to_string(std::max<size_t>(n_extr, 1));
    const ImVec2 max_label_size = ImGui::CalcTextSize(max_label.c_str(), NULL, true);
    const ImVec2 button_size(max_label_size.x + m_imgui->scaled(0.5f), 0.f);
    const int max_items_per_line = 8;
    const float item_width = button_size.x + m_imgui->scaled(1.5f);
    const float start_pos_x = ImGui::GetCursorPosX();

    for (int src = 0; src < (int)n_extr; ++src) {
        const unsigned int dst_filament_id = m_extruder_remap[src] < m_display_filament_ids.size() ? m_display_filament_ids[m_extruder_remap[src]] : 0;
        if (dst_filament_id == 0 || dst_filament_id > m_extruders_colors.size())
            continue;
        const ColorRGBA &dst_col = m_extruders_colors[dst_filament_id - 1];
        ImVec4 col_vec = ImGuiWrapper::to_ImVec4(dst_col);

        if (src % max_items_per_line != 0) {
            ImGui::SameLine(start_pos_x + item_width * (src % max_items_per_line));
        }
        std::string btn_id = "##remap_src_" + std::to_string(src);
        
        ImGuiColorEditFlags flags = ImGuiColorEditFlags_NoAlpha | ImGuiColorEditFlags_NoInputs |
                                    ImGuiColorEditFlags_NoLabel  | ImGuiColorEditFlags_NoPicker |
                                    ImGuiColorEditFlags_NoTooltip;
        if (m_selected_extruder_idx != src) flags |= ImGuiColorEditFlags_NoBorder;
        
        #ifdef __APPLE__
            ImGui::PushStyleColor(ImGuiCol_FrameBg, ImGuiWrapper::COL_ORCA);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.0);
            bool clicked = ImGui::ColorButton(btn_id.c_str(), col_vec, flags, button_size);
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(1);
        #else
            ImGui::PushStyleColor(ImGuiCol_FrameBg, ImGuiWrapper::COL_ORCA);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 2.0);
            bool clicked = ImGui::ColorButton(btn_id.c_str(), col_vec, flags, button_size);
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(1);
        #endif

        // overlay destination number with proper contrast calculation
        std::string dst_txt = std::to_string(m_extruder_remap[src] + 1);
        float gray = 0.299f * dst_col.r() + 0.587f * dst_col.g() + 0.114f * dst_col.b();
        ImVec2 txt_sz = ImGui::CalcTextSize(dst_txt.c_str());
        ImVec2 pos = ImGui::GetItemRectMin();
        ImVec2 size = ImGui::GetItemRectSize();
        
        if (gray * 255.f < 80.f)
            ImGui::GetWindowDrawList()->AddText(
                ImVec2(pos.x + (size.x - txt_sz.x) * 0.5f, pos.y + (size.y - txt_sz.y) * 0.5f),
                IM_COL32(255,255,255,255), dst_txt.c_str());
        else
            ImGui::GetWindowDrawList()->AddText(
                ImVec2(pos.x + (size.x - txt_sz.x) * 0.5f, pos.y + (size.y - txt_sz.y) * 0.5f),
                IM_COL32(0,0,0,255), dst_txt.c_str());

        // popup with possible destinations
        std::string pop_id = "popup_" + std::to_string(src);
        if (clicked) {
            // Calculate popup position centered below the current button
            ImVec2 button_pos = ImGui::GetItemRectMin();
            ImVec2 button_size = ImGui::GetItemRectSize();
            ImVec2 popup_pos(button_pos.x + button_size.x * 0.5f, button_pos.y + button_size.y);
            
            // Set popup styling BEFORE opening popup
            ImGui::SetNextWindowPos(popup_pos, ImGuiCond_Appearing, ImVec2(0.5f, -0.1f));
            ImGui::SetNextWindowBgAlpha(1.0f); // Ensure full opacity
            ImGui::OpenPopup(pop_id.c_str());
        }
        
        // Apply popup styling before BeginPopup using standard Orca colors
        ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 4.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
        ImGui::PushStyleColor(ImGuiCol_PopupBg, m_is_dark_mode ? ImGuiWrapper::COL_WINDOW_BG_DARK : ImGuiWrapper::COL_WINDOW_BG);
        ImGui::PushStyleColor(ImGuiCol_Border, m_is_dark_mode ? ImVec4(0.5f, 0.5f, 0.5f, 1.0f) : ImVec4(0.6f, 0.6f, 0.6f, 1.0f));
        
        if (ImGui::BeginPopup(pop_id.c_str())) {
            const float popup_start_pos_x = ImGui::GetCursorPosX();
            
            for (int dst = 0; dst < (int)n_extr; ++dst) {
                const unsigned int popup_filament_id = m_display_filament_ids[dst];
                if (popup_filament_id == 0 || popup_filament_id > m_extruders_colors.size())
                    continue;
                const ColorRGBA &dst_col_popup = m_extruders_colors[popup_filament_id - 1];
                ImVec4 dst_vec = ImGuiWrapper::to_ImVec4(dst_col_popup);
                if (dst % max_items_per_line != 0)
                    ImGui::SameLine(popup_start_pos_x + item_width * (dst % max_items_per_line));
                std::string dst_btn = "##dst_" + std::to_string(src) + "_" + std::to_string(dst);
                
                // Apply same styling to destination buttons
                ImGuiColorEditFlags dst_flags = ImGuiColorEditFlags_NoAlpha | ImGuiColorEditFlags_NoInputs |
                                               ImGuiColorEditFlags_NoLabel | ImGuiColorEditFlags_NoPicker |
                                               ImGuiColorEditFlags_NoTooltip;
                // Show border for currently selected destination filament
                if (m_extruder_remap[src] != dst) dst_flags |= ImGuiColorEditFlags_NoBorder;
                
                #ifdef __APPLE__
                    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImGuiWrapper::COL_ORCA);
                    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
                    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.0);
                    bool dst_clicked = ImGui::ColorButton(dst_btn.c_str(), dst_vec, dst_flags, button_size);
                    ImGui::PopStyleVar(2);
                    ImGui::PopStyleColor(1);
                #else
                    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImGuiWrapper::COL_ORCA);
                    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0);
                    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 2.0);
                    bool dst_clicked = ImGui::ColorButton(dst_btn.c_str(), dst_vec, dst_flags, button_size);
                    ImGui::PopStyleVar(2);
                    ImGui::PopStyleColor(1);
                #endif
                
                // overlay destination number on popup buttons
                std::string dst_num_txt = std::to_string(dst + 1);
                float dst_gray = 0.299f * dst_col_popup.r() + 0.587f * dst_col_popup.g() + 0.114f * dst_col_popup.b();
                ImVec2 dst_txt_sz = ImGui::CalcTextSize(dst_num_txt.c_str());
                ImVec2 dst_pos = ImGui::GetItemRectMin();
                ImVec2 dst_size = ImGui::GetItemRectSize();
                
                if (dst_gray * 255.f < 80.f)
                    ImGui::GetWindowDrawList()->AddText(
                        ImVec2(dst_pos.x + (dst_size.x - dst_txt_sz.x) * 0.5f, dst_pos.y + (dst_size.y - dst_txt_sz.y) * 0.5f),
                        IM_COL32(255,255,255,255), dst_num_txt.c_str());
                else
                    ImGui::GetWindowDrawList()->AddText(
                        ImVec2(dst_pos.x + (dst_size.x - dst_txt_sz.x) * 0.5f, dst_pos.y + (dst_size.y - dst_txt_sz.y) * 0.5f),
                        IM_COL32(0,0,0,255), dst_num_txt.c_str());
                
                if (dst_clicked)
                {
                    m_extruder_remap[src] = dst;
                    // update the source button color immediately
                    ImGui::CloseCurrentPopup();
                }
            }
            ImGui::EndPopup();
        }
        
        // Clean up popup styling (always pop, whether popup was open or not)
        ImGui::PopStyleColor(2); // PopupBg and Border
        ImGui::PopStyleVar(2);   // PopupRounding and PopupBorderSize
    }

    ImGui::Dummy(ImVec2(0.0f, ImGui::GetFontSize() * 0.3f));

    if (m_imgui->button(m_desc.at("remap"))) {
        remap_filament_assignments();
        m_show_filament_remap_ui = false;
    }

    ImGui::SameLine();
    if (m_imgui->button(m_desc.at("cancel_remap")))
        m_show_filament_remap_ui = false;
}

void GLGizmoMmuSegmentation::remap_filament_assignments()
{
    if (m_extruder_remap.empty())
        return;

    constexpr size_t MAX_EBT = (size_t)EnforcerBlockerType::ExtruderMax;
    EnforcerBlockerStateMap state_map;

    // identity mapping by default
    for (size_t i = 0; i <= MAX_EBT; ++i)
        state_map[i] = static_cast<EnforcerBlockerType>(i);

    size_t n_extr = std::min({m_extruder_remap.size(), m_display_filament_ids.size(), MAX_EBT});
    bool   any_change = false;
    for (size_t src = 0; src < n_extr; ++src) {
        const size_t dst = m_extruder_remap[src];
        if (dst >= m_display_filament_ids.size())
            continue;

        const unsigned int src_state = m_display_filament_ids[src];
        const unsigned int dst_state = m_display_filament_ids[dst];
        if (src_state == 0 || dst_state == 0 || src_state > MAX_EBT || dst_state > MAX_EBT || src_state == dst_state)
            continue;

        state_map[src_state] = static_cast<EnforcerBlockerType>(dst_state);

        any_change = true;
    }
    if (!any_change)
        return;

    ModelObject* selected_object = m_c->selection_info()->model_object();
    if (selected_object == nullptr)
        return;
    Plater*    plater = wxGetApp().plater();
    PartPlate* plate  = plater->get_partplate_list().get_selected_plate();
    if (m_remap_entire_plate && plate == nullptr)
        return;

    Plater::TakeSnapshot snapshot(plater, _u8L("Remap filament assignments"), UndoRedo::SnapshotType::GizmoAction);

    bool updated = false;
    const ModelObjectPtrs& objects = wxGetApp().model().objects;
    for (size_t obj_idx = 0; obj_idx < objects.size(); ++obj_idx) {
        ModelObject* object = objects[obj_idx];
        if (m_remap_entire_plate) {
            bool on_plate = false;
            for (size_t instance_idx = 0; instance_idx < object->instances.size(); ++instance_idx)
                on_plate |= plate->contain_instance(int(obj_idx), int(instance_idx));
            if (!on_plate)
                continue;
        } else if (object != selected_object)
            continue;

        bool   object_updated = false;
        size_t mesh_idx       = 0;
        for (ModelVolume* volume : object->volumes) {
            if (!volume->is_model_part())
                continue;
            if (object == selected_object) {
                // Use the live selectors to include the current painting session.
                TriangleSelectorGUI* selector = m_triangle_selectors[mesh_idx].get();
                selector->remap_triangle_state(state_map);
                selector->request_update_render_data(true);
                object_updated |= volume->mmu_segmentation_facets.set(*selector);
            } else if (!volume->mmu_segmentation_facets.empty()) {
                TriangleSelector selector(volume->mesh());
                selector.deserialize(volume->mmu_segmentation_facets.get_data(), false, EnforcerBlockerType::ExtruderMax);
                selector.remap_triangle_state(state_map);
                object_updated |= volume->mmu_segmentation_facets.set(selector);
            }
            ++mesh_idx;
        }
        if (object_updated) {
            wxGetApp().obj_list()->update_info_items(obj_idx);
            // Every instance shares the painting; invalidate every affected plate.
            for (size_t instance_idx = 0; instance_idx < object->instances.size(); ++instance_idx)
                plater->get_partplate_list().notify_instance_update(int(obj_idx), int(instance_idx));
            updated = true;
        }
    }

    if (updated) {
        plater->get_notification_manager()->push_notification(_L("Filament remapping finished.").ToStdString());
        m_parent.post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
        plater->notify_filament_usage_changed();
        if (Collab::CollabSession* collab = Collab::CollabSessionManager::get(); collab != nullptr)
            collab->sync_paint_state();
        m_parent.set_as_dirty();
    }
}

} // namespace Slic3r
