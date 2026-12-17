#ifndef slic3r_GLGizmoPainterBase_hpp_
#define slic3r_GLGizmoPainterBase_hpp_

#include "GLGizmoBase.hpp"

#include "slic3r/GUI/GLModel.hpp"

#include "libslic3r/ObjectID.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/Model.hpp"

#include <cereal/types/vector.hpp>
#include <GL/glew.h>

#include <memory>


namespace Slic3r::GUI {

enum class SLAGizmoEventType : unsigned char;
class ClippingPlane;
struct Camera;
class GLGizmoMmuSegmentation;
class Selection;

// Orca: painting timings shown in the render statistics overlay (Develop mode, Ctrl+Shift+Space).
struct PaintingStats
{
    double last_event_ms         = 0.;
    double last_render_update_ms = 0.;
    // Stroke end: the undo snapshot, then storing the painting in the model.
    double last_snapshot_ms      = 0.;
    double last_model_update_ms  = 0.;
    size_t chunks_rebuilt        = 0;
    size_t leaf_triangles        = 0;

    static PaintingStats& get()
    {
        static PaintingStats stats;
        return stats;
    }
};

enum class PainterGizmoType {
    FDM_SUPPORTS,
    SEAM,
    MM_SEGMENTATION,
    FUZZY_SKIN
};

class TriangleSelectorGUI : public TriangleSelector {
public:
    explicit TriangleSelectorGUI(const TriangleMesh& mesh, float edge_limit = 0.6f)
        : TriangleSelector(mesh, edge_limit) {}
    virtual ~TriangleSelectorGUI() = default;

    virtual void render(ImGuiWrapper* imgui, const Transform3d& matrix);
    //void         render(const Transform3d& matrix) { this->render(nullptr, matrix); }
    void         set_wireframe_needed(bool need_wireframe) { m_need_wireframe = need_wireframe; }
    bool         get_wireframe_needed() { return m_need_wireframe; }
    void         SetPointerPreviewEnabled(bool enabled) { m_pointer_preview_enabled = enabled; }

    // BBS
    void request_update_render_data(bool paint_changed = false, bool full_update = true)
    {
        m_update_render_data = true;
        m_paint_changed |= paint_changed;
        m_full_paint_update |= paint_changed && full_update;
    }

    // BBS
    static ColorRGBA enforcers_color;
    static ColorRGBA blockers_color;

#ifdef PRUSASLICER_TRIANGLE_SELECTOR_DEBUG
    void render_debug(ImGuiWrapper* imgui);
    bool m_show_triangles{false};
    bool m_show_invalid{false};
#endif

protected:
    bool m_update_render_data = false;
    // BBS
    bool m_paint_changed     = true;
    bool m_full_paint_update = true;

    static ColorRGBA get_seed_fill_color(const ColorRGBA &base_color);

private:
    void update_render_data();

    GLModel                m_iva_enforcers;
    GLModel                m_iva_blockers;
    std::array<GLModel, 3> m_iva_seed_fills;
#ifdef PRUSASLICER_TRIANGLE_SELECTOR_DEBUG
    std::array<GLModel, 3> m_varrays;
#endif // PRUSASLICER_TRIANGLE_SELECTOR_DEBUG

protected:
    GLModel                      m_paint_contour;
    uint64_t                     m_paint_contour_revision = std::numeric_limits<uint64_t>::max();

    void update_paint_contour();
    void render_paint_contour(const Transform3d& matrix);

    bool                                m_need_wireframe {false};
    bool                                m_pointer_preview_enabled {false};
};

// BBS
struct TrianglePatch {
    std::vector<float>  patch_vertices;
    std::vector<int> triangle_indices;
    // Floats per vertex in patch_vertices: 3 for positions, 6 with barycentric coordinates for the wireframe.
    int vertex_stride = 3;
    std::vector<int> facet_indices;
    EnforcerBlockerType type = EnforcerBlockerType::NONE;
    std::set<EnforcerBlockerType> neighbor_types;
    // if area is larger than GapAreaMax, stop accumulate left triangle areas to improve performance
    float area = 0.f;

    bool is_fragment() const;
};

class TriangleSelectorPatch : public TriangleSelectorGUI {
public:
    explicit TriangleSelectorPatch(const TriangleMesh& mesh, const std::vector<ColorRGBA> ebt_colors, float edge_limit = 0.6f, bool /*use_render_chunks*/ = false)
        : TriangleSelectorGUI(mesh, edge_limit), m_ebt_colors(ebt_colors) {}
    ~TriangleSelectorPatch() override { release_geometry(); release_base_surface(); }

    // Render current selection. Transformation matrices are supposed
    // to be already set.
    void render(ImGuiWrapper* imgui, const Transform3d& matrix) override;
    // TriangleSelector.m_triangles => m_gizmo_scene.triangle_patches
    void update_triangles_per_type();
    // m_gizmo_scene.triangle_patches => TriangleSelector.m_triangles
    void update_selector_triangles();
    void update_triangles_per_patch();

    void set_ebt_colors(const std::vector<ColorRGBA> ebt_colors)
    {
        if (m_ebt_colors.size() != ebt_colors.size())
            request_update_render_data(true);
        m_ebt_colors = ebt_colors;
    }
    void set_filter_state(bool is_filter_state);
    bool get_filter_state() const { return m_filter_state; }
    std::vector<unsigned int> DetachGlResources();
    void ReleaseGlResources();

    constexpr static float GapAreaMin = 0.f;
    constexpr static float GapAreaMax = 5.f;
    constexpr static float GapAreaStep = 0.2f;

    // BBS: fix me
    static float gap_area;

protected:
    // Release the geometry data, release OpenGL VBOs.
    void release_geometry();
    // Finalize the initialization of the geometry, upload the geometry to OpenGL VBO objects
    // and possibly releasing it if it has been loaded into the VBOs.
    void finalize_vertices();
    // Finalize the initialization of the indices, upload the indices to OpenGL VBO objects
    // and possibly releasing it if it has been loaded into the VBOs.
    void finalize_triangle_indices();

    void finalize_triangle_indices(size_t first, size_t last);

    void clear()
    {
        // BBS
        this->m_vertices_VBO_ids.clear();
        this->m_vertex_counts.clear();

        for (TrianglePatch& patch : this->m_triangle_patches)
        {
            patch.patch_vertices.clear();
            patch.triangle_indices.clear();
        }
        this->m_triangle_patches.clear();
        m_dirty_render_chunks.clear();
        m_dirty_render_chunk_indices.clear();
    }

    [[nodiscard]] inline bool has_VBOs(size_t triangle_indices_idx) const
    {
        assert(triangle_indices_idx < this->m_triangle_patches.size());
        return this->m_vertices_VBO_ids[triangle_indices_idx] != 0 && this->m_vertex_counts[triangle_indices_idx] != 0;
    }

    //std::vector<float>          m_patch_vertices;
    std::vector<TrianglePatch>  m_triangle_patches;

    // When the triangle indices are loaded into the graphics card as Vertex Buffer Objects,
    // the above mentioned std::vectors are cleared and the following variables keep their original length.
    std::vector<size_t>         m_vertex_counts;

    // IDs of the Vertex Array Objects, into which the geometry has been loaded.
    // Zero if the VBOs are not sent to GPU yet.
    //unsigned int                m_vertices_VBO_id{ 0 };
    std::vector<unsigned int>   m_vertices_VBO_ids;

    std::vector<ColorRGBA> m_ebt_colors;

    bool                        m_filter_state = false;

private:
    // A brush edit rebuilds only the chunks containing touched original triangles.
    // Subdivision and garbage collection preserve those original triangle indices.
    static constexpr size_t RENDER_CHUNK_SIZE = 8192;
    // Orca: chunks hold nearby original facets, see build_render_chunks().
    std::vector<uint32_t>         m_facet_chunks;
    std::vector<std::vector<int>> m_chunk_facets;
    void                          build_render_chunks();
    size_t                        render_chunk_count() const;
    std::vector<bool>       m_dirty_render_chunks;
    std::vector<size_t>     m_dirty_render_chunk_indices;
    // Leaf triangles per chunk, for the render statistics overlay.
    std::vector<size_t>     m_chunk_leaf_counts;
    bool                    m_render_wireframe = false;

    // Orca: the unsplit original mesh, drawn just behind the painted triangles. Splitting a
    // triangle leaves its unsplit neighbour with T-junctions, which rasterise as pixel cracks.
    // Without this the far side of the model shows through them as specks of an unrelated colour.
    unsigned int            m_base_VBO_id      = 0;
    size_t                  m_base_vertex_count = 0;
    void                    render_base_surface(GLShaderProgram& shader);
    void                    release_base_surface();

    void on_triangle_painted(int facet_idx) override;
    void update_render_chunk(size_t chunk_idx);
    void append_triangle_to_patch(int facet_idx, size_t patch_offset);
    void update_render_data();
    void render(int buffer_idx, bool show_wireframe=false);
};


// Following class is a base class for a gizmo with ability to paint on mesh
// using circular blush (such as FDM supports gizmo and seam painting gizmo).
// The purpose is not to duplicate code related to mesh painting.
class GLGizmoPainterBase : public GLGizmoBase
{
private:
    ObjectID m_old_mo_id;
    size_t m_old_volumes_size = 0;
    void on_render() override {}

public:
    GLGizmoPainterBase(GLCanvas3D& parent, const std::string& icon_filename, unsigned int sprite_id);
    ~GLGizmoPainterBase() override;
    void data_changed(bool is_serializing) override;
    virtual bool gizmo_event(SLAGizmoEventType action, const Vec2d& mouse_position, bool shift_down, bool alt_down, bool control_down);
    void FinishPaintingInteraction();
    void SplitPaintingStroke();
    // Drops the current stroke without storing it in the model.
    void ResetPaintingStroke();
    // Orca: is a mouse button held for a stroke that is not stored in the model yet?
    bool is_painting() const { return m_button_down != Button::None; }
    void DetachTriangleSelectorGlResources();
    void ReleaseTriangleSelectorGlResources();

    // Following function renders the triangles and cursor. Having this separated
    // from usual on_render method allows to render them before transparent
    // objects, so they can be seen inside them. The usual on_render is called
    // after all volumes (including transparent ones) are rendered.
    virtual void render_painter_gizmo() = 0;

    virtual const float get_cursor_radius_min() const { return CursorRadiusMin; }
    virtual const float get_cursor_radius_max() const { return CursorRadiusMax; }
    virtual const float get_cursor_radius_step() const { return CursorRadiusStep; }

    // BBS: just for CursorType::HeightRange
    virtual const float get_cursor_height_min() const { return CursorHeightMin; }
    virtual const float get_cursor_height_max() const { return CursorHeightMax; }
    virtual const float get_cursor_height_step() const { return CursorHeightStep; }

    /// <summary>
    /// Implement when want to process mouse events in gizmo
    /// Click, Right click, move, drag, ...
    /// </summary>
    /// <param name="mouse_event">Keep information about mouse click</param>
    /// <returns>Return True when use the information and don't want to
    /// propagate it otherwise False.</returns>
    bool on_mouse(const wxMouseEvent &mouse_event) override;

    // Whether strokes of this gizmo are synchronized in a collaboration
    // session (currently only multi-material color painting).
    virtual bool is_collab_paint_gizmo() const { return false; }
    // Filament colour currently selected in this gizmo, broadcast to the other
    // collaborators so they can see what colour we are painting with. The
    // palette lives in the derived gizmo, so the base class asks for it here.
    virtual ColorRGBA get_collab_paint_color() const { return ColorRGBA(0.5f, 0.5f, 0.5f, 1.0f); }

protected:
    // Renders the brush cursors of remote collaboration users.
    void render_collab_cursors();
    // Renders the 2D presence overlay listing who is currently painting and
    // which filament colour they have selected. Must be called from an ImGui
    // pass, not from the 3D render pass.
    void render_collab_overlay();
    virtual void render_triangles(const Selection& selection) const;
    void render_cursor();
    void paint_polygon(const std::vector<Vec2d>& points);
    void render_cursor_circle();
    void render_cursor_sphere(const Transform3d& trafo) const;
    // BBS
    void render_cursor_height_range(const Transform3d& trafo) const;
    //BBS: add logic to distinguish the first_time_update and later_update
    virtual void update_model_object() = 0;
    virtual void update_from_model_object(bool first_update) = 0;

    virtual ColorRGBA get_cursor_sphere_left_button_color() const  { return { 0.0f, 0.0f, 1.0f, 0.25f }; }
    virtual ColorRGBA get_cursor_sphere_right_button_color() const { return { 1.0f, 0.0f, 0.0f, 0.25f }; }
    // BBS
    virtual ColorRGBA get_cursor_hover_color() const { return { 0.f, 0.f, 0.f, 0.25f }; }

    virtual EnforcerBlockerType get_left_button_state_type() const { return EnforcerBlockerType::ENFORCER; }
    virtual EnforcerBlockerType get_right_button_state_type() const { return EnforcerBlockerType::BLOCKER; }

    // Orca: states the next paint operation is allowed to overwrite on the given mesh. An empty
    // list (the default) paints over everything. Derived gizmos return a non-empty list to offer
    // a "replace this filament only" mode, which the base class applies for the paint operation.
    virtual std::vector<EnforcerBlockerType> get_replace_filter_states(int /* mesh_idx */) const { return {}; }

    float m_cursor_radius = 1.f;
    // BBS
    float m_cursor_height = 0.2f;
    static constexpr float CursorRadiusMin  = 0.4f; // cannot be zero
    static constexpr float CursorRadiusMax  = 8.f;
    static constexpr float CursorRadiusStep = 0.2f;
    static constexpr float CursorHeightMin = 0.1f; // cannot be zero
    static constexpr float CursorHeightMax = 8.f;
    static constexpr float CursorHeightStep = 0.2f;

    // Orca: thickness of the full depth height band. The band is centered on the cursor height so a flat face
    // right at the clicked height is always covered, and it can be much thicker than the regular height range.
    float m_deep_height = 1.f;
    static constexpr float DeepHeightMin  = 0.05f;
    static constexpr float DeepHeightMax  = 50.f;
    static constexpr float DeepHeightStep = 1.2f; // multiplicative step of the mouse wheel

    bool  is_deep_height_range() const { return m_cursor_type == TriangleSelector::CursorType::HEIGHT_RANGE_DEEP; }
    bool  is_any_height_range() const { return m_cursor_type == TriangleSelector::CursorType::HEIGHT_RANGE || is_deep_height_range(); }
    // Bottom of the height band for a cursor hitting the model at the given world height.
    float height_range_bottom(float hit_z) const { return is_deep_height_range() ? hit_z - 0.5f * m_deep_height : hit_z; }
    // Thickness of the height band of the active tool.
    float height_range_thickness() const { return is_deep_height_range() ? m_deep_height : m_cursor_height; }

    // For each model-part volume, store status and division of the triangles.
    std::vector<std::unique_ptr<TriangleSelectorGUI>> m_triangle_selectors;

    TriangleSelector::CursorType m_cursor_type = TriangleSelector::SPHERE;

    enum class ToolType {
        BRUSH,
        BUCKET_FILL,
        MAGIC_FILL,
        SMART_FILL,
        // BBS
        GAP_FILL,
    };

    struct ProjectedMousePosition
    {
        Vec3f  mesh_hit;
        int    mesh_idx;
        size_t facet_idx;
    };

    // BBS: projected result of mouse height range for a mesh
    struct ProjectedHeightRange
    {
        float   z_world;
        int     mesh_idx;
        size_t  first_facet_idx;
    };

    bool     m_triangle_splitting_enabled = true;
    ToolType m_tool_type                  = ToolType::BRUSH;
    float    m_smart_fill_angle           = 30.f;

    bool     m_paint_on_overhangs_only          = false;
    float    m_highlight_by_angle_threshold_deg = 0.f;

    GLModel m_circle;
    Vec2d m_old_center{ Vec2d::Zero() };
    float m_old_cursor_radius{ 0.0f };
    static constexpr float SmartFillAngleMin  = 0.0f;
    static constexpr float SmartFillAngleMax  = 90.f;
    static constexpr float SmartFillAngleStep = 1.f;

    // Orca: paint behavior enchancement
    bool m_vertical_only = false;
    bool m_horizontal_only = false;

    // It stores the value of the previous mesh_id to which the seed fill was applied.
    // It is used to detect when the mouse has moved from one volume to another one.
    int      m_seed_fill_last_mesh_id     = -1;
    // Orca: per mesh, the seed fill revision that the current stroke has already applied.
    std::vector<uint64_t> m_applied_seed_fill_revisions;

    enum class Button {
        None,
        Left,
        Right
    };

    struct ClippingPlaneDataWrapper
    {
        std::array<float, 4> clp_dataf;
        std::array<float, 2> z_range;
    };

    ClippingPlaneDataWrapper get_clipping_plane_data() const;

    TriangleSelector::ClippingPlane get_clipping_plane_in_volume_coordinates(const Transform3d &trafo) const;

private:
    std::vector<std::vector<ProjectedMousePosition>> get_projected_mouse_positions(const Vec2d &mouse_position, double resolution, const std::vector<Transform3d> &trafo_matrices) const;

    std::vector<ProjectedHeightRange> get_projected_height_range(const Vec2d& mouse_position, double resolution, const std::vector<const ModelVolume*>& part_volumes, const std::vector<Transform3d>& trafo_matrices) const;

    bool is_mesh_point_clipped(const Vec3d& point, const Transform3d& trafo) const;
    void update_raycast_cache(const Vec2d& mouse_position,
                              const Camera& camera,
                              const std::vector<Transform3d>& trafo_matrices) const;

    static std::shared_ptr<GLModel> s_sphere;

    bool m_internal_stack_active = false;
    bool m_schedule_update = false;
    Vec2d m_last_mouse_click = Vec2d::Zero();

    Button m_button_down = Button::None;
    EState m_old_state = Off; // to be able to see that the gizmo has just been closed (see on_set_state)

    // Following cache holds result of a raycast query. The queries are asked
    // during rendering the sphere cursor and painting, this saves repeated
    // raycasts when the mouse position is the same as before.
    struct RaycastResult {
        Vec2d mouse_position;
        int mesh_id;
        Vec3f hit;
        size_t facet;
    };
    mutable RaycastResult m_rr = {Vec2d::Zero(), -1, Vec3f::Zero(), 0};

    // BBS
    // Contours of one volume at one height, cached until the height, mesh or world transformation changes.
    struct CutContours
    {
        GLModel             contours;
        double              cut_z{ 0.0 };
        ObjectID            volume_id;
        const TriangleMesh* mesh{ nullptr };
        Transform3d         trafo{ Transform3d::Identity() };
        bool                valid{ false };
    };
    mutable std::vector<CutContours> m_cut_contours;
    mutable int                      m_volumes_index = 0;
    mutable float       m_cursor_z{0};
    mutable double      m_height_start_z_in_imgui{0};
    mutable bool        m_is_set_height_start_z_by_imgui{false};
    mutable Vec2i32       m_height_start_pos{0, 0};
    mutable bool        m_is_cursor_in_imgui{false};
    BoundingBoxf3 bounding_box() const;
    void update_contours(int i, const ModelVolume& volume, const Transform3d& world_trafo, float cursor_z, float max_z, float min_z) const;

protected:
    void on_set_state() override;
    virtual void on_opening() = 0;
    virtual void on_shutdown() = 0;
    virtual PainterGizmoType get_painter_type() const = 0;

    bool on_is_activable() const override;
    bool on_is_selectable() const override;
    void on_load(cereal::BinaryInputArchive& ar) override;
    void on_save(cereal::BinaryOutputArchive& ar) const override {}
    CommonGizmosDataID on_get_requirements() const override;
    bool wants_enter_leave_snapshots() const override { return true; }

    virtual wxString handle_snapshot_action_name(bool shift_down, Button button_down) const = 0;

    friend class ::Slic3r::GUI::GLGizmoMmuSegmentation;
};


} // namespace Slic3r::GUI

#endif // slic3r_GLGizmoPainterBase_hpp_
