#ifndef slic3r_GLGizmoMmuSegmentation_hpp_
#define slic3r_GLGizmoMmuSegmentation_hpp_

#include "GLGizmoPainterBase.hpp"
#include "libslic3r/MixedFilament.hpp"

namespace Slic3r::GUI {

class GLMmSegmentationGizmo3DScene
{
public:
    GLMmSegmentationGizmo3DScene() = delete;

    explicit GLMmSegmentationGizmo3DScene(size_t triangle_indices_buffers_count)
    {
    }

    virtual ~GLMmSegmentationGizmo3DScene() { release_geometry(); }

    [[nodiscard]] inline bool has_VBOs(size_t triangle_indices_idx) const
    {
        assert(triangle_indices_idx < this->triangle_patches.size());
        return this->triangle_indices_VBO_ids[triangle_indices_idx] != 0;
    }

    // Release the geometry data, release OpenGL VBOs.
    void release_geometry();
    // Finalize the initialization of the geometry, upload the geometry to OpenGL VBO objects
    // and possibly releasing it if it has been loaded into the VBOs.
    void finalize_vertices();
    // Finalize the initialization of the indices, upload the indices to OpenGL VBO objects
    // and possibly releasing it if it has been loaded into the VBOs.
    void finalize_triangle_indices();

    void clear()
    {
        this->vertices.clear();
        // BBS
        this->triangle_indices_VBO_ids.clear();
        this->triangle_indices_sizes.clear();

        for (TrianglePatch& patch : this->triangle_patches)
            patch.triangle_indices.clear();
        this->triangle_patches.clear();
    }

    void render(size_t triangle_indices_idx) const;

    std::vector<float>            vertices;
    //std::vector<std::vector<int>> triangle_indices;

    // BBS
    std::vector<TrianglePatch>    triangle_patches;

    // When the triangle indices are loaded into the graphics card as Vertex Buffer Objects,
    // the above mentioned std::vectors are cleared and the following variables keep their original length.
    std::vector<size_t> triangle_indices_sizes;

    // IDs of the Vertex Array Objects, into which the geometry has been loaded.
    // Zero if the VBOs are not sent to GPU yet.
    unsigned int              vertices_VBO_id{0};
    std::vector<unsigned int> triangle_indices_VBO_ids;
};

class GLGizmoMmuSegmentation : public GLGizmoPainterBase
{
public:
    GLGizmoMmuSegmentation(GLCanvas3D& parent, const std::string& icon_filename, unsigned int sprite_id);
    ~GLGizmoMmuSegmentation() override = default;

    void render_painter_gizmo() override;

    void data_changed(bool is_serializing) override;

    // Re-sync the in-memory painting session from the model after an external
    // rewrite of mmu_segmentation_facets (e.g. batch color-match apply).
    void refresh_from_model();

    // Keep this in sync with the shared triangle-selector state range.
    static const constexpr size_t EXTRUDERS_LIMIT = static_cast<size_t>(EnforcerBlockerType::ExtruderMax);

    const float get_cursor_radius_min() const override { return CursorRadiusMin; }

    // BBS
    bool on_number_key_down(int number);
    bool on_key_down_select_tool_type(int keyCode);
    bool gizmo_event(SLAGizmoEventType action, const Vec2d& mouse_position, bool shift_down, bool alt_down, bool control_down) override;

    // Collaborative painting: color strokes are synchronized in a session.
    bool is_collab_paint_gizmo() const override { return true; }
    ColorRGBA get_collab_paint_color() const override
    {
        if (m_selected_extruder_idx < m_extruders_colors.size())
            return m_extruders_colors[m_selected_extruder_idx];
        return ColorRGBA(0.5f, 0.5f, 0.5f, 1.0f);
    }
    // Reloads the triangle selector of one model-part volume from remotely
    // received paint data (indexed among model-part volumes only).
    void collab_update_volume(int vol_idx, const TriangleSelector::TriangleSplittingData &data);

protected:
    // BBS
    ColorRGBA get_cursor_hover_color() const override;
    void on_set_state() override;
    bool on_mouse(const wxMouseEvent& event) override;
    std::vector<Vec2d> m_polygon_points;

    EnforcerBlockerType get_left_button_state_type() const override
    {
        if (m_selected_extruder_idx < m_display_filament_ids.size())
            return EnforcerBlockerType(m_display_filament_ids[m_selected_extruder_idx]);
        return EnforcerBlockerType::Extruder1;
    }
    EnforcerBlockerType get_right_button_state_type() const override { return EnforcerBlockerType(-1); }

    // Orca: "replace only" painting - limits every tool to recoloring a single existing filament.
    std::vector<EnforcerBlockerType> get_replace_filter_states(int mesh_idx) const override;

    void on_render_input_window(float x, float y, float bottom_limit) override;
    std::string on_get_name() const override;
    void show_tooltip_information(float caption_max, float x, float y);
    bool on_is_selectable() const override;
    bool on_is_activable() const override;

    wxString handle_snapshot_action_name(bool shift_down, Button button_down) const override;

    std::string get_gizmo_entering_text() const override { return "Entering color painting"; }
    std::string get_gizmo_leaving_text() const override { return "Leaving color painting"; }
    std::string get_action_snapshot_name() const override { return "Color painting editing"; }

    // BBS
    size_t                            m_selected_extruder_idx = 0;
    std::vector<ColorRGBA>            m_extruders_colors;
    std::vector<unsigned int>         m_display_filament_ids;
    std::vector<int>                  m_volumes_extruder_idxs;

    // BBS
    wchar_t                           m_current_tool = 0;
    bool                              m_detect_geometry_edge = true;
    
    // Filament remap feature
    std::vector<size_t>               m_extruder_remap;      // index → target extruder index
    bool                              m_show_filament_remap_ui = false;
    bool                              m_remap_entire_plate     = false;

    // Orca: replace-only painting. While enabled, painting recolors just m_replace_source_idx.
    bool                              m_replace_only = false;
    size_t                            m_replace_source_idx = 0;

    // Geometry-aware automatic painting. Entries are indexed by the actual
    // filament ID minus one, so palette reordering does not change the choice.
    std::vector<bool> m_auto_paint_filaments;
    float             m_auto_paint_boundary_preference = 75.f;

    // Orca: despeckle. Painted regions of up to this area (mm^2) are merged into the color around them.
    float             m_speck_max_area = 1.f;
    // Lines and dashes narrower than this (mm) are merged as well, whatever their area. 0 turns it off.
    float             m_speck_max_width = 1.5f;
    // Only the lines of the selected filament are merged: a stray line can be as wide as a wanted trim of another color.
    bool              m_speck_lines_selected_only = true;
    // How far around a speck (mm, along the surface) the surrounding colors are sampled.
    float             m_speck_blend_radius = 3.f;
    // Orca: smooth edges. How far around a border (mm, along the surface) the colors are blended.
    float             m_smooth_radius = 1.f;

    // Minimal context for gradient rendering; only physical_colors is used
    MixedFilamentDisplayContext       m_mixed_display_context;

    static const constexpr float      CursorRadiusMin = 0.1f; // cannot be zero
    static const constexpr float      SpeckAreaMin    = 0.01f;
    static const constexpr float      SpeckAreaMax    = 100.f;
    static const constexpr float      SpeckWidthMax   = 5.f;
    static const constexpr float      SpeckRadiusMin  = 0.2f;
    static const constexpr float      SpeckRadiusMax  = 30.f;
    static const constexpr float      SmoothRadiusMin = 0.2f;
    static const constexpr float      SmoothRadiusMax = 10.f;

private:
    bool on_init() override;

    // BBS. remove const.
    void update_model_object() override;
    //BBS: add logic to distinguish the first_time_update and later_update
    void update_from_model_object(bool first_update = false) override;
    void tool_changed(wchar_t old_tool, wchar_t new_tool);

    void on_opening() override;
    void on_shutdown() override;
    PainterGizmoType get_painter_type() const override;

    void init_model_triangle_selectors();
    // Orca: updates the existing selectors to the painting stored in the model, touching only the triangles that differ.
    // Returns false without changing anything if the selectors were not made for the volumes of the selected object.
    bool restore_model_triangle_selectors();

    // What each of m_triangle_selectors was made for. Holding the mesh keeps its address from being reused.
    struct SelectorSource
    {
        ObjectID                            volume_id;
        std::shared_ptr<const TriangleMesh> mesh;
    };
    std::vector<SelectorSource> m_selector_sources;

    // BBS
    void update_triangle_selectors_colors();
    void init_extruders_data();
    void init_extruders_data(const std::vector<ColorRGBA> &extruder_colors);
    void auto_paint_model();
    void remove_specks();
    void smooth_edges();

    // Filament remapping methods
    void remap_filament_assignments();
    void render_filament_remap_ui(float window_width, float max_tooltip_width);

    // This map holds all translated description texts, so they can be easily referenced during layout calculations
    // etc. When language changes, GUI is recreated and this class constructed again, so the change takes effect.
    std::map<std::string, wxString> m_desc;
};

} // namespace Slic3r


#endif // slic3r_GLGizmoMmuSegmentation_hpp_
