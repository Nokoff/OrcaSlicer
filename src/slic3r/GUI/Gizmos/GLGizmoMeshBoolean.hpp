#ifndef slic3r_GLGizmoMeshBoolean_hpp_
#define slic3r_GLGizmoMeshBoolean_hpp_

#include "GLGizmoBase.hpp"
#include "GLGizmosCommon.hpp"
#include "slic3r/GUI/GLModel.hpp"
#include "libslic3r/Model.hpp"

#include <array>
#include <atomic>
#include <limits>
#include <mutex>
#include <optional>

namespace Slic3r {

namespace GUI {

enum class MeshBooleanSelectingState {
    Undef,
    SelectSource,
    SelectTool,

};
enum class MeshBooleanOperation{
    Undef,
    Union,
    Difference,
    Intersection,
};
struct VolumeInfo {
    ModelVolume* mv{ nullptr };
    int volume_idx{-1};
    Transform3d trafo;
    void reset() {
        mv = nullptr;
        volume_idx = -1;
        trafo = Transform3d::Identity();
    };
    template<class Archive>
    void serialize(Archive& ar) {
        ar(volume_idx, trafo);
    }
};
// Shown to the user as "Advanced Cut".
class GLGizmoMeshBoolean : public GLGizmoBase
{
public:
    // What becomes of the material a cut takes away.
    enum class RemovedPiece { Parts, Object, Delete };

    // Cuts the part selected in the 3D view out of every other part of its object, as "Cut out of model"
    // in the part's right-click menu does. Opens the tool for as long as the cut takes.
    static void cut_with_selected_part(RemovedPiece removed_piece);

    GLGizmoMeshBoolean(GLCanvas3D& parent, const std::string& icon_filename, unsigned int sprite_id);
    ~GLGizmoMeshBoolean();

    void set_enable(bool enable) { m_enable = enable; }
    bool get_enable() { return m_enable; }
    MeshBooleanSelectingState get_selecting_state() { return m_selecting_state; }
    void set_src_volume(ModelVolume* mv) { 
        clear_preview();
        m_src.mv = mv;
        if (m_src.mv == m_tool.mv)
            m_tool.reset();
    }
    void set_tool_volume(ModelVolume* mv) { 
        clear_preview();
        m_tool.mv = mv;
        if (m_tool.mv == m_src.mv)
            m_src.reset();
    }

    bool gizmo_event(SLAGizmoEventType action, const Vec2d &mouse_position, bool shift_down, bool alt_down, bool control_down);

    /// <summary>
    /// Implement when want to process mouse events in gizmo
    /// Click, Right click, move, drag, ...
    /// </summary>
    /// <param name="mouse_event">Keep information about mouse click</param>
    /// <returns>Return True when use the information and don't want to
    /// propagate it otherwise False.</returns>
    bool on_mouse(const wxMouseEvent &mouse_event) override;

protected:
    virtual bool on_init() override;
    virtual std::string on_get_name() const override;
    virtual bool on_is_activable() const override;
    virtual void on_render() override;
    virtual void on_set_state() override;
    virtual CommonGizmosDataID on_get_requirements() const override;
    virtual void on_render_input_window(float x, float y, float bottom_limit);

    void on_load(cereal::BinaryInputArchive &ar) override;
    void on_save(cereal::BinaryOutputArchive &ar) const override;

private:
    // Shape cuts with another part of the object, usually a negative part.
    enum class CutterKind { Shape, Brush, Polygon };

    struct Settings
    {
        CutterKind cutter_kind = CutterKind::Shape;
        RemovedPiece removed_piece = RemovedPiece::Parts;
        // Difference: cut every part of the object the cutter reaches, not only the clicked one.
        bool cut_all_parts = true;
        int new_face_filament = 0; // 0 inherits the target volume's base filament.
    };

    // A cut asked for from the right-click menu.
    struct MenuCut
    {
        ObjectID cutter_id;
        // The tool's own settings, put back when it closes.
        Settings saved_settings;
        bool started = false;
    };

    struct PreviewSurface
    {
        std::unique_ptr<GLModel> model;
        ColorRGBA color;
        Vec3d center = Vec3d::Zero();
    };

    struct HiddenPreviewVolume
    {
        int object_idx = -1;
        int volume_idx = -1;
        int instance_idx = -1;
        ObjectID volume_id;
        bool was_active = true;
    };

    struct PreviewFacetData
    {
        indexed_triangle_set facets;
        int filament = 1;
        // Belongs to the cut-out piece rather than to what is left of the part.
        bool removed = false;
    };

    struct PreviewAnnotations
    {
        TriangleSelector::TriangleSplittingData supported;
        TriangleSelector::TriangleSplittingData seam;
        TriangleSelector::TriangleSplittingData mmu;
        TriangleSelector::TriangleSplittingData fuzzy;
    };

    // One part of the object under the cut: which part it was when the cut started, and what becomes of it.
    struct PreviewPart
    {
        ObjectID id;
        const TriangleMesh* source_mesh = nullptr;
        ObjectBase::Timestamp config_timestamp = 0;
        ObjectBase::Timestamp mmu_timestamp = 0;
        ObjectBase::Timestamp support_timestamp = 0;
        ObjectBase::Timestamp seam_timestamp = 0;
        ObjectBase::Timestamp fuzzy_timestamp = 0;
        Transform3d transform = Transform3d::Identity();

        // The cutter does not reach this part; it stays as it is.
        bool unchanged = false;
        // Unchanged because the whole part lies inside the cutter and stays as the separate part it already is.
        bool inside_cutter = false;
        // Result in model-object coordinates. Empty if the cut takes the whole part.
        TriangleMesh mesh;
        PreviewAnnotations annotations;
        // The material taken away, in model-object coordinates. Only computed for parts cut in two:
        // a part that goes as a whole is copied instead.
        TriangleMesh removed_mesh;
        PreviewAnnotations removed_annotations;
    };

    struct Preview
    {
        MeshBooleanOperation operation = MeshBooleanOperation::Undef;
        ObjectID object_id;
        ObjectID tool_id;
        uint64_t cutter_revision = 0;
        // Cut with a brush stroke or an outline rather than with a part.
        bool drawn_cutter = false;
        const TriangleMesh* tool_mesh = nullptr;
        Transform3d tool_transform = Transform3d::Identity();
        Transform3d cutter_instance_transform = Transform3d::Identity();
        int cutter_instance_idx = -1;
        bool delete_input = false;
        RemovedPiece removed_piece = RemovedPiece::Delete;
        std::vector<PreviewPart> parts;

        // Nothing is left of any part the cut touches.
        bool empty() const;
    };

    // What the worker needs of a part, copied so it never reads the model.
    struct PartInput
    {
        TriangleMesh mesh;
        std::string name;
        int filament = 1;
        std::optional<TriangleSelector::SavedPainting> painting;
        std::shared_ptr<const TriangleMesh> paint_mesh;
    };

    struct PreviewWork
    {
        std::atomic<bool> cancelled{ false };
        std::mutex mutex;
        bool done = false;
        bool success = false;
        Preview snapshot;
        bool apply_on_completion = false;
        // The worker writes these before setting done; the GUI reads them after. One per snapshot part.
        std::vector<PreviewPart> results;
        std::vector<std::vector<PreviewFacetData>> surfaces;
        std::string failed_part;
        int new_face_filament = 0;
        // Inputs held until the worker starts. Only one Boolean runs at a time and a
        // cancelled one cannot be interrupted, so a new request waits for it to end.
        bool started = false;
        std::vector<PartInput> part_inputs;
        // Usually one cutter; a brush stroke that crosses itself gives several,
        // subtracted in turn.
        std::vector<TriangleMesh> tool_inputs;
        std::string operation;
    };

    bool m_enable{ false };
    MeshBooleanOperation m_operation_mode;
    MeshBooleanSelectingState m_selecting_state;
    bool m_diff_delete_input = false;
    bool m_inter_delete_input = false;
    Settings m_settings;
    std::optional<MenuCut> m_menu_cut;
    double m_brush_radius = 3.0;
    bool m_brush_stroke_active = false;
    std::vector<Vec3d> m_brush_stroke_points;
    uint64_t m_cutter_revision = 0;
    VolumeInfo m_src;
    VolumeInfo m_tool;
    std::optional<Preview> m_preview;
    std::shared_ptr<PreviewWork> m_preview_work;
    std::vector<PreviewSurface> m_preview_surfaces;
    GLModel m_brush_cursor_circle;
    Vec2d m_brush_cursor_center = Vec2d::Constant(std::numeric_limits<double>::lowest());
    double m_brush_cursor_screen_radius = -1.0;
    std::vector<HiddenPreviewVolume> m_preview_hidden_volumes;

    std::string m_shown_warning;

    void show_warning(const std::string& text);
    void close_warning();
    const ModelObject* selected_object() const;
    static int count_model_parts(const ModelObject& object);
    // Whether the cut goes through every part rather than only m_src.
    bool cuts_all_parts() const;
    // The parts the operation changes.
    std::vector<ModelVolume*> target_volumes() const;
    // Cutting all parts needs no clicked source, but the cut itself expects one.
    void ensure_source_volume();
    void select_cutter(int volume_idx);
    // Cuts with the selected shape. A negative part is used up: the cut replaces what it did.
    bool cut_with_shape(bool apply_on_completion);
    // Adds a primitive as a negative part and leaves the tool, so it can be moved into place.
    void add_shape(const std::string& type_name);
    void start_menu_cut();
    void render_shape_input();
    static bool compute_part(const PreviewWork& work, const PartInput& input, const std::vector<TriangleMesh>& tools,
                             PreviewPart& part, std::vector<PreviewFacetData>& surfaces);
    // Replaces or removes the cut parts and, if asked, adds the removed material as a new object.
    void commit_preview(ModelObject& object, Preview&& preview);
    // Adds the material cut from source to object as a part that keeps source's settings and paint.
    static ModelVolume* add_removed_part(ModelObject& object, PreviewPart& part, const ModelVolume& source);
    // Builds the removed material as one object in scratch, at the selected instance's position.
    ModelObject* build_removed_object(Model& scratch, const ModelObject& object, Preview& preview) const;
    std::vector<Vec2d> m_polygon_points;
    Eigen::Matrix4d m_polygon_view_projection = Eigen::Matrix4d::Identity();
    std::array<int, 4> m_polygon_viewport{};
    int m_polygon_instance_idx = -1;
    // Left button held after a click that placed a corner. The small drag most
    // clicks carry would otherwise rotate the camera, which clears the outline.
    bool m_polygon_press_active = false;
    Vec2d m_polygon_press_position = Vec2d::Zero();
    Transform3d m_polygon_instance_transform = Transform3d::Identity();

    void finish_polygon(bool apply_on_completion);
    TriangleMesh make_polygon_cutter_mesh() const;
    std::vector<TriangleMesh> make_brush_cutter_meshes() const;
    void render_brush_cursor();
    bool create_preview(const std::string& operation, bool delete_input, bool apply_on_completion = false);
    void finish_preview(Preview preview, std::vector<std::vector<PreviewFacetData>> surfaces);
    bool poll_preview_work();
    void cancel_preview_work();
    // Shows a wait cursor over the canvas while a cut is computing.
    void update_busy_cursor();
    bool m_busy_cursor = false;
    // Starts the worker for work unless another one is still running; returns false only if no thread could be created.
    bool start_preview_work(const std::shared_ptr<PreviewWork>& work);
    bool preview_is_current() const;
    void apply_preview();
    void clear_preview();
    void hide_preview_inputs();
    void restore_preview_inputs();
    void render_preview();
};

} // namespace GUI
} // namespace Slic3r

#endif // slic3r_GLGizmoMeshBoolean_hpp_
