#ifndef libslic3r_TriangleSelector_hpp_
#define libslic3r_TriangleSelector_hpp_

// #define PRUSASLICER_TRIANGLE_SELECTOR_DEBUG


#include <algorithm>
#include <cfloat>
#include <cstdint>
#include <limits>
#include <functional>
#include <optional>
#include "Point.hpp"
#include "TriangleMesh.hpp"

namespace Slic3r {

enum class EnforcerBlockerType : int16_t {
    // Maximum is 3. The value is serialized in TriangleSelector into 2 bits.
    NONE      = 0,
    ENFORCER  = 1,
    BLOCKER   = 2,
    // For the fuzzy skin, we use just two values (NONE and FUZZY_SKIN).
    FUZZY_SKIN = ENFORCER,
    // Extruder states are serialized using a 2-bit prefix plus one or more 4-bit nibbles.
    // This allows more than 16 painted states while keeping backward compatibility.
    Extruder1 = ENFORCER,
    Extruder2 = BLOCKER,
    Extruder3,
    Extruder4,
    Extruder5,
    Extruder6,
    Extruder7,
    Extruder8,
    Extruder9,
    Extruder10,
    Extruder11,
    Extruder12,
    Extruder13,
    Extruder14,
    Extruder15,
    Extruder16,
    ExtruderMax = 255
};

// Type alias for the state mapping array to improve code readability
using EnforcerBlockerStateMap = std::array<EnforcerBlockerType, (size_t)EnforcerBlockerType::ExtruderMax + 1>;

// Following class holds information about selected triangles. It also has power
// to recursively subdivide the triangles and make the selection finer.
class TriangleSelector
{
protected:
    class Triangle;
    struct Vertex;

public:
    enum CursorType {
        CIRCLE,
        SPHERE,
        POINTER,
        // BBS
        HEIGHT_RANGE,
        GAP_FILL,
        // Orca: height band that paints every facet inside it, internal shells and inner walls included.
        HEIGHT_RANGE_DEEP,
    };

    struct ClippingPlane
    {
        Vec3f normal;
        float offset;
        ClippingPlane() : normal{0.f, 0.f, 1.f}, offset{FLT_MAX} {};
        explicit ClippingPlane(const std::array<float, 4> &clp) : normal{clp[0], clp[1], clp[2]}, offset{clp[3]} {}

        bool is_active() const { return offset != FLT_MAX; }

        bool is_mesh_point_clipped(const Vec3f &point) const { return normal.dot(point) - offset > 0.f; }
    };

    class Cursor
    {
    public:
        Cursor()          = delete;
        virtual ~Cursor() = default;

        bool is_pointer_in_triangle(const Triangle &tr, const std::vector<Vertex> &vertices) const;

        virtual bool is_mesh_point_inside(const Vec3f &point) const = 0;
        virtual bool is_pointer_in_triangle(const Vec3f &p1, const Vec3f &p2, const Vec3f &p3) const = 0;
        virtual int  vertices_inside(const Triangle &tr, const std::vector<Vertex> &vertices) const;
        virtual bool is_edge_inside_cursor(const Triangle &tr, const std::vector<Vertex> &vertices) const = 0;
        virtual bool is_facet_visible(int facet_idx, const std::vector<Vec3f> &face_normals) const = 0;
        // Longest edge, in mesh units, that triangle splitting keeps for this cursor.
        virtual float edge_limit() const { return std::min(radius / 5.f, 0.05f); }

        static bool is_facet_visible(const Cursor &cursor, int facet_idx, const std::vector<Vec3f> &face_normals);

    protected:
        explicit Cursor(const Vec3f &source_, float radius_world, const Transform3d &trafo_, const ClippingPlane &clipping_plane_);

        // Orca: brush edges are split to a tenth of the brush radius, between 0.05 mm and 0.2 mm in world units.
        float brush_edge_limit() const { return std::clamp(radius_world / 10.f, 0.05f, 0.2f) * world_to_mesh; }

        Transform3f trafo;
        Vec3f       source;

        bool        uniform_scaling;
        Transform3f trafo_normal;
        float       radius;
        float       radius_sqr;
        float       radius_world;
        // Scale from world to mesh units (the average scale for non-uniform transformations).
        float       world_to_mesh;
        Vec3f       dir = Vec3f(0.f, 0.f, 0.f);

        ClippingPlane clipping_plane; // Clipping plane to limit painting to not clipped facets only

        friend TriangleSelector;
    };

    class SinglePointCursor : public Cursor
    {
    public:
        SinglePointCursor()           = delete;
        ~SinglePointCursor() override = default;

        bool is_pointer_in_triangle(const Vec3f &p1, const Vec3f &p2, const Vec3f &p3) const override;

        static std::unique_ptr<Cursor> cursor_factory(const Vec3f &center, const Vec3f &camera_pos, const float cursor_radius, const CursorType cursor_type, const Transform3d &trafo_matrix, const ClippingPlane &clipping_plane)
        {
            assert(cursor_type == TriangleSelector::CursorType::CIRCLE || cursor_type == TriangleSelector::CursorType::SPHERE);
            if (cursor_type == TriangleSelector::CursorType::SPHERE)
                return std::make_unique<TriangleSelector::Sphere>(center, camera_pos, cursor_radius, trafo_matrix, clipping_plane);
            else
                return std::make_unique<TriangleSelector::Circle>(center, camera_pos, cursor_radius, trafo_matrix, clipping_plane);
        }

        static std::unique_ptr<Cursor> cursor_factory(float z_world, const Vec3f& camera_pos, const float height, const Transform3d& trafo_matrix, const ClippingPlane& clipping_plane, bool full_depth = false)
        {
            return std::make_unique<TriangleSelector::HeightRange>(z_world, camera_pos, height, trafo_matrix, clipping_plane, full_depth);
        }

    protected:
        explicit SinglePointCursor(const Vec3f &center_, const Vec3f &source_, float radius_world, const Transform3d &trafo_, const ClippingPlane &clipping_plane_);

        Vec3f center;
    };

    class DoublePointCursor : public Cursor
    {
    public:
        DoublePointCursor()           = delete;
        ~DoublePointCursor() override = default;

        bool is_pointer_in_triangle(const Vec3f &p1, const Vec3f &p2, const Vec3f &p3) const override;

        static std::unique_ptr<Cursor> cursor_factory(const Vec3f &first_center, const Vec3f &second_center, const Vec3f &camera_pos, const float cursor_radius, const CursorType cursor_type, const Transform3d &trafo_matrix, const ClippingPlane &clipping_plane)
        {
            assert(cursor_type == TriangleSelector::CursorType::CIRCLE || cursor_type == TriangleSelector::CursorType::SPHERE);
            if (cursor_type == TriangleSelector::CursorType::SPHERE)
                return std::make_unique<TriangleSelector::Capsule3D>(first_center, second_center, camera_pos, cursor_radius, trafo_matrix, clipping_plane);
            else
                return std::make_unique<TriangleSelector::Capsule2D>(first_center, second_center, camera_pos, cursor_radius, trafo_matrix, clipping_plane);
        }

    protected:
        explicit DoublePointCursor(const Vec3f &first_center_, const Vec3f &second_center_, const Vec3f &source_, float radius_world, const Transform3d &trafo_, const ClippingPlane &clipping_plane_);

        Vec3f first_center;
        Vec3f second_center;
    };

    class Sphere : public SinglePointCursor
    {
    public:
        Sphere() = delete;
        explicit Sphere(const Vec3f &center_, const Vec3f &source_, float radius_world, const Transform3d &trafo_, const ClippingPlane &clipping_plane_)
            : SinglePointCursor(center_, source_, radius_world, trafo_, clipping_plane_){};
        ~Sphere() override = default;

        bool is_mesh_point_inside(const Vec3f &point) const override;
        bool is_edge_inside_cursor(const Triangle &tr, const std::vector<Vertex> &vertices) const override;
        float edge_limit() const override { return brush_edge_limit(); }
        bool is_facet_visible(int facet_idx, const std::vector<Vec3f> &face_normals) const override { return true; }
    };

    class Circle : public SinglePointCursor
    {
    public:
        Circle() = delete;
        explicit Circle(const Vec3f &center_, const Vec3f &source_, float radius_world, const Transform3d &trafo_, const ClippingPlane &clipping_plane_)
            : SinglePointCursor(center_, source_, radius_world, trafo_, clipping_plane_){};
        ~Circle() override = default;

        bool is_mesh_point_inside(const Vec3f &point) const override;
        bool is_edge_inside_cursor(const Triangle &tr, const std::vector<Vertex> &vertices) const override;
        float edge_limit() const override { return brush_edge_limit(); }
        bool is_facet_visible(int facet_idx, const std::vector<Vec3f> &face_normals) const override
        {
            return TriangleSelector::Cursor::is_facet_visible(*this, facet_idx, face_normals);
        }
    };

    // BBS
    class HeightRange : public SinglePointCursor
    {
    public:
        HeightRange() = delete;
        // BBS: set cursor_radius to 0.1 for high smooth edge
        // Orca: a full depth band tests every facet of the mesh against the band on its own. It does not depend on
        // mesh connectivity, facet orientation, the clipping plane or the overhang filter, so internal shells,
        // inner walls and cut caps are painted exactly like the outer skin.
        explicit HeightRange(float z_world_, const Vec3f& source_, float height_, const Transform3d& trafo_, const ClippingPlane& clipping_plane_, bool full_depth_ = false)
            : SinglePointCursor(Vec3f(0.f, 0.f, 0.f), source_, 1.f, trafo_, clipping_plane_), m_z_world(z_world_), m_height(height_), m_full_depth(full_depth_) {}
        ~HeightRange() override = default;

        bool is_full_depth() const { return m_full_depth; }

        bool is_pointer_in_triangle(const Vec3f& p1, const Vec3f& p2, const Vec3f& p3) const override;
        bool is_mesh_point_inside(const Vec3f& point) const override;
        bool is_edge_inside_cursor(const Triangle& tr, const std::vector<Vertex>& vertices) const override;
        float edge_limit() const override { return 0.1f; }
        bool is_facet_visible(int facet_idx, const std::vector<Vec3f>& face_normals) const override
        {
            return true;
        }
    private:
        // Tolerance of the band edges. Facets lying flat on a band edge (cut caps, floors of internal cavities)
        // must count as inside, and the facet and vertex tests have to agree on that.
        static constexpr float BandTolerance = 0.02f;

        float m_z_world;
        float m_height;
        bool  m_full_depth;
    };

    class Capsule3D : public DoublePointCursor
    {
    public:
        Capsule3D() = delete;
        explicit Capsule3D(const Vec3f &first_center_, const Vec3f &second_center_, const Vec3f &source_, float radius_world, const Transform3d &trafo_, const ClippingPlane &clipping_plane_)
            : TriangleSelector::DoublePointCursor(first_center_, second_center_, source_, radius_world, trafo_, clipping_plane_)
        {}
        ~Capsule3D() override = default;

        bool is_mesh_point_inside(const Vec3f &point) const override;
        bool is_edge_inside_cursor(const Triangle &tr, const std::vector<Vertex> &vertices) const override;
        float edge_limit() const override { return brush_edge_limit(); }
        bool is_facet_visible(int facet_idx, const std::vector<Vec3f> &face_normals) const override { return true; }
    };

    class Capsule2D : public DoublePointCursor
    {
    public:
        Capsule2D() = delete;
        explicit Capsule2D(const Vec3f &first_center_, const Vec3f &second_center_, const Vec3f &source_, float radius_world, const Transform3d &trafo_, const ClippingPlane &clipping_plane_)
            : TriangleSelector::DoublePointCursor(first_center_, second_center_, source_, radius_world, trafo_, clipping_plane_)
        {}
        ~Capsule2D() override = default;

        bool is_mesh_point_inside(const Vec3f &point) const override;
        bool is_edge_inside_cursor(const Triangle &tr, const std::vector<Vertex> &vertices) const override;
        float edge_limit() const override { return brush_edge_limit(); }
        bool is_facet_visible(int facet_idx, const std::vector<Vec3f> &face_normals) const override
        {
            return TriangleSelector::Cursor::is_facet_visible(*this, facet_idx, face_normals);
        }
    };

    struct TriangleBitStreamMapping
    {
        // Index of the triangle to which we assign the bitstream containing splitting information.
        int triangle_idx        = -1;
        // Index of the first bit of the bitstream assigned to this triangle.
        int bitstream_start_idx = -1;

        TriangleBitStreamMapping() = default;
        explicit TriangleBitStreamMapping(int triangleIdx, int bitstreamStartIdx) : triangle_idx(triangleIdx), bitstream_start_idx(bitstreamStartIdx) {}

        friend bool operator==(const TriangleBitStreamMapping &lhs, const TriangleBitStreamMapping &rhs) { return lhs.triangle_idx == rhs.triangle_idx && lhs.bitstream_start_idx == rhs.bitstream_start_idx; }
        friend bool operator!=(const TriangleBitStreamMapping &lhs, const TriangleBitStreamMapping &rhs) { return !(lhs == rhs); }

    private:
        friend class cereal::access;
        template<class Archive> void serialize(Archive &ar) { ar(triangle_idx, bitstream_start_idx); }
    };

    struct TriangleSplittingData {
        // Vector of triangles and its indexes to the bitstream.
        std::vector<TriangleBitStreamMapping> triangles_to_split;
        // Bit stream containing splitting information.
        std::vector<bool>                     bitstream;
        // Array indicating which triangle state types are used (encoded inside bitstream).
        std::vector<bool>                     used_states { std::vector<bool>(static_cast<size_t>(EnforcerBlockerType::ExtruderMax) + 1, false) };

        TriangleSplittingData() = default;

        friend bool operator==(const TriangleSplittingData &lhs, const TriangleSplittingData &rhs) {
            return lhs.triangles_to_split == rhs.triangles_to_split
                && lhs.bitstream          == rhs.bitstream
                && lhs.used_states        == rhs.used_states;
        }

        friend bool operator!=(const TriangleSplittingData &lhs, const TriangleSplittingData &rhs) { return !(lhs == rhs); }

        // Reset all used states before they are recomputed based on the bitstream.
        void reset_used_states() {
            used_states.resize(static_cast<size_t>(EnforcerBlockerType::ExtruderMax) + 1, false);
            std::fill(used_states.begin(), used_states.end(), false);
        }

        // Update used states based on the bitstream. It just iterated over the bitstream from the bitstream_start_idx till the end.
        void update_used_states(size_t bitstream_start_idx);

    private:
        friend class cereal::access;
        // Orca: cereal stores a std::vector<bool> one byte and one call per bit, and a vector of structs one element at
        // a time. The undo stack stores this data on every paint stroke, so both are stored as plain integer arrays,
        // which cereal copies in bulk. This format only lives in memory (undo stack, collaboration messages).
        static std::vector<uint64_t> pack_bits(const std::vector<bool> &bits);
        static void unpack_bits(const std::vector<uint64_t> &words, uint64_t num_bits, std::vector<bool> &bits);
        template<class Archive> void save(Archive &ar) const
        {
            std::vector<int32_t> mapping;
            mapping.reserve(2 * triangles_to_split.size());
            for (const TriangleBitStreamMapping &m : triangles_to_split) {
                mapping.push_back(m.triangle_idx);
                mapping.push_back(m.bitstream_start_idx);
            }
            ar(mapping, uint64_t(bitstream.size()), pack_bits(bitstream), uint64_t(used_states.size()), pack_bits(used_states));
        }
        template<class Archive> void load(Archive &ar)
        {
            std::vector<int32_t>  mapping;
            uint64_t              bitstream_size = 0, used_states_size = 0;
            std::vector<uint64_t> bitstream_words, used_states_words;
            ar(mapping, bitstream_size, bitstream_words, used_states_size, used_states_words);
            triangles_to_split.clear();
            triangles_to_split.reserve(mapping.size() / 2);
            for (size_t i = 0; i + 1 < mapping.size(); i += 2)
                triangles_to_split.emplace_back(mapping[i], mapping[i + 1]);
            unpack_bits(bitstream_words, bitstream_size, bitstream);
            unpack_bits(used_states_words, used_states_size, used_states);
        }
    };

    std::pair<std::vector<Vec3i32>, std::vector<Vec3i32>> precompute_all_neighbors() const;
    // Orca: the result of precompute_all_neighbors(), cached until the topology of the split tree changes.
    const std::pair<std::vector<Vec3i32>, std::vector<Vec3i32>>& all_neighbors();
    void precompute_all_neighbors_recursive(int facet_idx, const Vec3i32 &neighbors, const Vec3i32 &neighbors_propagated, std::vector<Vec3i32> &neighbors_out, std::vector<Vec3i32> &neighbors_normal_out) const;

    // Set a limit to the edge length, below which the edge will not be split by select_patch().
    // Called by select_patch() internally. Made public for debugging purposes, see TriangleSelectorGUI::render_debug().
    void set_edge_limit(float edge_limit);

    // Create new object on a TriangleMesh. The referenced mesh must
    // stay valid, a ptr to it is saved and used.
    explicit TriangleSelector(const TriangleMesh& mesh, float edge_limit = 0.6f);
    virtual ~TriangleSelector() = default;

    // Returns the facet_idx of the unsplit triangle containing the "hit". Returns -1 if the triangle isn't found.
    bool paint_visible_facets(EnforcerBlockerType state, const std::vector<EnforcerBlockerType>& filter,
                              const Transform3d& transform,
                              const std::function<bool(const std::array<Vec3f, 3>&)>& crosses_boundary,
                              const std::function<bool(const Vec3f&, int)>& contains);

    [[nodiscard]] int select_unsplit_triangle(const Vec3f &hit, int facet_idx) const;
    [[nodiscard]] int select_unsplit_triangle(const Vec3f &hit, int facet_idx, const Vec3i32 &neighbors) const;
    // Orca: is the unsplit triangle under the hit point already selected by the current seed or bucket fill?
    [[nodiscard]] bool is_selected_by_seed_fill(const Vec3f &hit, int facet_idx) const
    {
        const int leaf = select_unsplit_triangle(hit, facet_idx);
        return leaf >= 0 && m_triangles[leaf].is_selected_by_seed_fill();
    }

    // Select all triangles fully inside the circle, subdivide where needed.
    void select_patch(int                       facet_start,                   // facet of the original mesh (unsplit) that the hit point belongs to
                      std::unique_ptr<Cursor> &&cursor,                        // Cursor containing information about the point where to start, camera position (mesh coords), matrix to get from mesh to world, and its shape and type.
                      EnforcerBlockerType       new_state,                     // enforcer or blocker?
                      const Transform3d        &trafo_no_translate,            // matrix to get from mesh to world without translation
                      bool                      triangle_splitting,            // If triangles will be split base on the cursor or not
                      float                     highlight_by_angle_deg = 0.f); // The maximal angle of overhang. If it is set to a non-zero value, it is possible to paint only the triangles of overhang defined by this angle in degrees.

    void seed_fill_select_triangles(const Vec3f        &hit,                          // point where to start
                                    int                 facet_start,                  // facet of the original mesh (unsplit) that the hit point belongs to
                                    const Transform3d  &trafo_no_translate,           // matrix to get from mesh to world without translation
                                    const ClippingPlane &clp,                         // Clipping plane to limit painting to not clipped facets only
                                    float               seed_fill_angle,              // the maximal angle between two facets to be painted by the same color
                                    float               highlight_by_angle_deg = 0.f, // The maximal angle of overhang. If it is set to a non-zero value, it is possible to paint only the triangles of overhang defined by this angle in degrees.
                                    bool                force_reselection = false);   // force reselection of the triangle mesh even in cases that mouse is pointing on the selected triangle

    void bucket_fill_select_triangles(const Vec3f         &hit,                        // point where to start
                                      int                  facet_start,                // facet of the original mesh (unsplit) that the hit point belongs to
                                      const ClippingPlane &clp,                        // Clipping plane to limit painting to not clipped facets only
                                      float                seed_fill_angle,            // BBS: the maximal angle between two facets to be painted by the same color
                                      bool                 propagate,                  // if bucket fill is propagated to neighbor faces or if it fills the only facet of the modified mesh that the hit point belongs to.
                                      bool                 force_reselection = false); // force reselection of the triangle mesh even in cases that mouse is pointing on the selected triangle

    bool                 has_facets(EnforcerBlockerType state) const;
    static bool          has_facets(const TriangleSplittingData &data, EnforcerBlockerType test_state);
    int                  num_facets(EnforcerBlockerType state) const;
    // Which states the leaf triangles have, indexed by state. States past the end of the vector are not used.
    std::vector<bool>    get_used_states() const;
    // Get facets at a given state. Don't triangulate T-joints.
    indexed_triangle_set get_facets(EnforcerBlockerType state) const;
    // Get facets at a given state. Triangulate T-joints.
    indexed_triangle_set get_facets_strict(EnforcerBlockerType state) const;
    // Get edges around the selected area by seed fill.
    std::vector<Vec2i32> get_seed_fill_contour() const;

    // BBS
    void get_facets(std::vector<indexed_triangle_set>& facets_per_type) const;

    // Set facet of the mesh to a given state. Only works for original triangles.
    void set_facet(int facet_idx, EnforcerBlockerType state);

    // Clear everything and make the tree empty.
    void reset();

    // Remove all unnecessary data.
    void garbage_collect();

    // Orca: remap the state of triangles according to the state_map
    void remap_triangle_state(const EnforcerBlockerStateMap& state_map);


    // Store the division trees in compact form (a long stream of bits for each triangle of the original mesh).
    // First vector contains pairs of (triangle index, first bit in the second vector).
    TriangleSplittingData serialize() const;

    // Load serialized data. Assumes that correct mesh is loaded.
    void deserialize(const TriangleSplittingData& data,
                     bool                                                                  needs_reset = true,
                     EnforcerBlockerType                                                   max_ebt     = EnforcerBlockerType::ExtruderMax,
                     EnforcerBlockerType                                                   to_delete_filament = EnforcerBlockerType::NONE,
                     EnforcerBlockerType                                                   replace_filament   = EnforcerBlockerType::NONE,
                     const EnforcerBlockerStateMap                                        *state_map         = nullptr);

    // Orca: same resulting painting as deserialize(data, true, max_ebt), but only the trees of the original triangles that
    // differ from the data are replaced, each of them reported by on_triangle_painted(). Clears the seed fill selection.
    // Returns false if everything was rebuilt instead, as most triangles differed; nothing is reported then.
    bool restore(const TriangleSplittingData &data, EnforcerBlockerType max_ebt = EnforcerBlockerType::ExtruderMax);

    // Extract all used facet states from the given TriangleSplittingData.
    static std::vector<EnforcerBlockerType> extract_used_facet_states(const TriangleSplittingData &data);

    // For all triangles, remove the flag indicating that the triangle was selected by seed fill.
    void seed_fill_unselect_all_triangles();

    // For all triangles selected by seed fill, set new EnforcerBlockerType and remove flag indicating that triangle was selected by seed fill.
    // The operation may merge split triangles if they are being assigned the same color.
    void seed_fill_apply_on_triangles(EnforcerBlockerType new_state);

    // Orca: changes whenever the seed fill selection or the triangle tree changes, so its contour can be cached.
    uint64_t seed_fill_revision() const { return m_seed_fill_revision + m_topology_revision; }

    // Orca: despeckle. Every connected region of one state whose area is at most max_area is repainted with the state
    // that dominates the surface around it: all triangles of other states within blend_radius of the region, in every
    // direction, vote for their state with their area, weighted down with their distance. A dot or a line surrounded by
    // green turns green. Regions with no neighbor of another state (a small separate painted part) are left alone.
    // Thin lines and dashes narrower than max_width, and thin tabs sticking out of wider regions, are repainted the same
    // way whatever their area (0 turns this off), each filled by the colors along its sides up to its middle. A line
    // width tells nothing about which lines are wanted, as a stray dark line can be as wide as a white trim, so
    // line_state limits this to the lines of one state (-1 for all of them).
    // Areas and distances are measured after applying the linear part of the given transformation, so they are in world
    // units. Repeats until nothing changes. Returns the number of regions that were repainted.
    int remove_small_regions(float max_area, float max_width, float blend_radius, const Transform3d &trafo, int line_state = -1);

    // Orca: smooth edges. Rounds off the jagged borders between painted regions. The triangles within radius of a border
    // are first split into small ones, then each of them takes the state that dominates the surface around it within
    // radius (the vote of a triangle is its area, weighted down with its distance, and the walk follows the surface so
    // it never leaks through a thin wall). Corners get rounded, and tabs and notches narrower than about the radius
    // disappear. Distances are measured after applying the linear part of the given transformation, so they are in world
    // units. Returns the number of triangles that changed state.
    int smooth_boundaries(float radius, const Transform3d &trafo);

    // Painting data saved before an operation replaces a volume's mesh.
    struct SavedPainting
    {
        TriangleMesh          mesh;
        Transform3d           transform = Transform3d::Identity();
        TriangleSplittingData supported;
        TriangleSplittingData seam;
        TriangleSplittingData mmu;
        TriangleSplittingData fuzzy;
    };

    // Transfer paint to a decimated surface, whose vertices may have moved off the
    // original planes. Subdivide painting (not the target mesh) near colour borders.
    static TriangleSplittingData remap_painting_after_simplification(const indexed_triangle_set&  source_its,
                                                                     const TriangleSplittingData& source_painting,
                                                                     const indexed_triangle_set&  target_its,
                                                                     const std::function<void()>& throw_on_cancel = {});

    // Remap painting data from source mesh to target mesh using spatial mapping.
    // The transforms move both meshes into a common coordinate space. Apply the source
    // transform after deserializing: mirrored winding must not change the saved split tree.
    // Existing painting may be supplied when several source volumes are merged into one target volume.
    static TriangleSplittingData remap_painting(const indexed_triangle_set&                                               source_its,
                                                const TriangleSplittingData&                                              source_painting,
                                                const indexed_triangle_set&                                               target_its,
                                                const Transform3d&                                                        target_transform,
                                                const std::optional<std::reference_wrapper<const TriangleSplittingData>>& existing_painting,
                                                const Transform3d& source_transform = Transform3d::Identity(),
                                                const std::vector<uint8_t>* target_face_filter = nullptr,
                                                const std::vector<size_t>* target_face_source_faces = nullptr);

    // Orca: Restrict painting to triangles that currently hold one of the given states, so that a
    // single filament can be recolored inside an area without disturbing the other filaments there.
    // Triangles in any other state are left untouched and are not subdivided.
    // An empty list (the default) lets painting overwrite any state.
    void set_replace_filter(const std::vector<EnforcerBlockerType> &states) { m_replace_filter = states; }
    void clear_replace_filter() { m_replace_filter.clear(); }
    bool has_replace_filter() const { return !m_replace_filter.empty(); }

protected:
    // Triangle and info about how it's split.
    class Triangle {
    public:
        // Use TriangleSelector::push_triangle to create a new triangle.
        // It increments/decrements reference counter on vertices.
        Triangle(int a, int b, int c, int source_triangle, const EnforcerBlockerType init_state)
            : verts_idxs{a, b, c},
              source_triangle{source_triangle},
              state{init_state}
        {
            // Initialize bit fields. Default member initializers are not supported by C++17.
            m_selected_by_seed_fill = false;
            m_valid = true;
        }
        // Indices into m_vertices.
        std::array<int, 3> verts_idxs;

        // Index of the source triangle at the initial (unsplit) mesh.
        int source_triangle;

        // Children triangles.
        std::array<int, 4> children;

        // Set the division type.
        void set_division(int sides_to_split, int special_side_idx);

        // Get/set current state.
        void set_state(EnforcerBlockerType type) { assert(!is_split()); state = type; }
        EnforcerBlockerType get_state() const { assert(! is_split()); return state; }

        // Set if the triangle has been selected or unselected by seed fill.
        void select_by_seed_fill() { assert(! is_split()); m_selected_by_seed_fill = true; }
        void unselect_by_seed_fill() { assert(! is_split()); m_selected_by_seed_fill = false; }
        // Get if the triangle has been selected or not by seed fill.
        bool is_selected_by_seed_fill() const { assert(! is_split()); return m_selected_by_seed_fill; }

        // Is this triangle valid or marked to be removed?
        bool valid() const noexcept { return m_valid; }
        // Get info on how it's split.
        bool is_split() const noexcept { return number_of_split_sides() != 0; }
        int number_of_split_sides() const noexcept { return number_of_splits; }
        int special_side() const noexcept { assert(is_split()); return special_side_idx; }

    private:
        friend TriangleSelector;

        // Packing the rest of member variables into 4 bytes, aligned to 4 bytes boundary.
        char number_of_splits { 0 };
        // Index of a vertex opposite to the split edge (for number_of_splits == 1)
        // or index of a vertex shared by the two split edges (for number_of_splits == 2).
        // For number_of_splits == 3, special_side_idx is always zero.
        char special_side_idx { 0 };
        bool m_selected_by_seed_fill : 1;
        // Is this triangle valid or marked to be removed?
        bool m_valid : 1;

        // Orca:
        // IMPORTANT: `state` is intentionally placed after all other small members
        // to prevent compilers from packing it in a way that would create
        // data races during parallel processing. A write to `state` could
        // otherwise become a non-atomic read-modify-write on a memory word
        // that also contains other (bit-field) members, causing race conditions.
        EnforcerBlockerType state;
    };

    struct Vertex {
        explicit Vertex(const stl_vertex& vert)
            : v{vert},
              ref_cnt{0}
        {}
        stl_vertex v;
        int ref_cnt;
    };

    void append_touching_subtriangles(int itriangle, int vertexi, int vertexj, std::vector<int>& touching_subtriangles_out) const;
    // All unsplit triangles sharing an edge, or a part of it, with the given unsplit triangle.
    std::vector<int> get_touching_leaf_triangles(int facet_idx, const Vec3i32 &neighbors, const Vec3i32 &neighbors_propagated) const;
    // Same as above, replacing the contents of touching_out so that callers can reuse its storage.
    void get_touching_leaf_triangles(int facet_idx, const Vec3i32 &neighbors, const Vec3i32 &neighbors_propagated, std::vector<int> &touching_out) const;
    // Splits the unsplit triangles of the tree under facet_idx for which should_split() holds, until none is left or the
    // triangles are shorter than the edge limit. Uses m_cursor to decide how the edge length is measured.
    void refine_triangle_recursive(int facet_idx, const Vec3i32 &neighbors, const std::function<bool(int)> &should_split);
    bool verify_triangle_neighbors(const Triangle& tr, const Vec3i32& neighbors) const;


    // Lists of vertices and triangles, both original and new
    std::vector<Vertex> m_vertices;
    std::vector<Triangle> m_triangles;
    const TriangleMesh &m_mesh;
    const std::vector<Vec3i32> m_neighbors;
    const std::vector<Vec3f> m_face_normals;

    // BBS
    float m_edge_limit = 0.6f;

    // Number of invalid triangles (to trigger garbage collection).
    int m_invalid_triangles;

    // Limiting length of triangle side (squared).
    float m_edge_limit_sqr = 1.f;

    // Number of original vertices and triangles.
    int m_orig_size_vertices = 0;
    int m_orig_size_indices = 0;

    std::unique_ptr<Cursor> m_cursor;
    // Zero indicates an uninitialized state.

    // Orca: states that painting is allowed to overwrite. Empty means no restriction.
    std::vector<EnforcerBlockerType> m_replace_filter;

    // Original triangle indices remain stable when subdivision storage is compacted.
    // Renderers can use this notification to update only the touched part of a mesh.
    virtual void on_triangle_painted(int /* facet_idx */) {}

    // Private functions:
private:
    // A split triangle whose children are being read by deserialize_root().
    struct DeserializeParent {
        int     facet_id = 0;
        Vec3i32 neighbors { -1, -1, -1 };
        int     processed_children = 0;
        int     total_children = 0;
    };
    // Builds the tree of one original triangle, which must be unsplit. parents is only a buffer to be reused.
    void deserialize_root(const TriangleSplittingData &data, int triangle_id, int ibit, EnforcerBlockerType max_ebt,
                          EnforcerBlockerType to_delete_filament, EnforcerBlockerType replace_filament,
                          const EnforcerBlockerStateMap *state_map, std::vector<DeserializeParent> &parents);
    bool tree_matches(int facet_idx, const std::vector<bool> &bitstream, size_t &ibit, size_t end, EnforcerBlockerType max_ebt) const;

    // Track selected original roots, which stay valid through subdivision and compaction.
    std::vector<int>  m_seed_fill_roots;
    std::vector<bool> m_seed_fill_root_flags;
    void              select_by_seed_fill(int facet_idx);
    void              clear_seed_fill_recursive(int facet_idx);
    void              apply_seed_fill_recursive(int facet_idx, EnforcerBlockerType new_state);

    // Reuse brush traversal storage, clearing only the entries visited by a stroke.
    std::vector<bool> m_brush_visited;
    std::vector<int>  m_brush_queue;

    // Orca: incremented whenever triangles are added, removed or renumbered, so cached neighbors know when to rebuild.
    uint64_t                                              m_topology_revision      = 0;
    uint64_t                                              m_all_neighbors_revision = std::numeric_limits<uint64_t>::max();
    std::pair<std::vector<Vec3i32>, std::vector<Vec3i32>> m_all_neighbors;
    // Visited marks for fills: a triangle is visited when its stamp equals the current epoch, so nothing is cleared per fill.
    std::vector<uint32_t> m_visit_stamps;
    uint32_t              m_visit_epoch = 0;
    uint64_t              m_seed_fill_revision = 0;
    uint32_t              begin_visit();
    bool                  is_visited(int facet_idx) const { return m_visit_stamps[facet_idx] == m_visit_epoch; }
    void                  mark_visited(int facet_idx) { m_visit_stamps[facet_idx] = m_visit_epoch; }
    // Orca: may a triangle currently in this state be repainted?
    bool may_replace_state(EnforcerBlockerType state) const;
    bool select_triangle(int facet_idx, EnforcerBlockerType type, bool triangle_splitting);
    bool select_triangle_recursive(int facet_idx, const Vec3i32 &neighbors, EnforcerBlockerType type, bool triangle_splitting);
    void undivide_triangle(int facet_idx);
    void split_triangle(int facet_idx, const Vec3i32 &neighbors);
    void remove_useless_children(int facet_idx); // No hidden meaning. Triangles are meant.
    bool is_facet_clipped(int facet_idx, const ClippingPlane &clp) const;
    int  push_triangle(int a, int b, int c, int source_triangle, EnforcerBlockerType state = EnforcerBlockerType{0});
    void perform_split(int facet_idx, const Vec3i32 &neighbors, EnforcerBlockerType old_state);
    Vec3i32 child_neighbors(const Triangle &tr, const Vec3i32 &neighbors, int child_idx) const;
    Vec3i32 child_neighbors_propagated(const Triangle &tr, const Vec3i32 &neighbors_propagated, int child_idx, const Vec3i32 &child_neighbors) const;
    // Return child of itriangle at a CCW oriented side (vertexi, vertexj), either first or 2nd part.
    // If itriangle == -1 or if the side sharing (vertexi, vertexj) is not split, return -1.
    enum class Partition {
        First,
        Second,
    };
    int neighbor_child(const Triangle& tr, int vertexi, int vertexj, Partition partition) const;
    int neighbor_child(int itriangle, int vertexi, int vertexj, Partition partition) const;
    int triangle_midpoint(const Triangle& tr, int vertexi, int vertexj) const;
    int triangle_midpoint(int itriangle, int vertexi, int vertexj) const;
    int triangle_midpoint_or_allocate(int itriangle, int vertexi, int vertexj);

    static std::pair<int, int> triangle_subtriangles(const Triangle &tr, int vertexi, int vertexj);
    std::pair<int, int>        triangle_subtriangles(int itriangle, int vertexi, int vertexj) const;

    //void append_touching_subtriangles(int itriangle, int vertexi, int vertexj, std::vector<int> &touching_subtriangles_out) const;
    void append_touching_edges(int itriangle, int vertexi, int vertexj, std::vector<Vec2i32> &touching_edges_out) const;

#ifndef NDEBUG
    //bool verify_triangle_neighbors(const Triangle& tr, const Vec3i32& neighbors) const;
    bool verify_triangle_midpoints(const Triangle& tr) const;
#endif // NDEBUG

    void get_facets_strict_recursive(
        const Triangle                              &tr,
        const Vec3i32                                 &neighbors,
        EnforcerBlockerType                          state,
        std::vector<stl_triangle_vertex_indices>    &out_triangles) const;
    void get_facets_split_by_tjoints(const Vec3i32 &vertices, const Vec3i32 &neighbors, std::vector<stl_triangle_vertex_indices> &out_triangles) const;

    void get_seed_fill_contour_recursive(int facet_idx, const Vec3i32 &neighbors, const Vec3i32 &neighbors_propagated, std::vector<Vec2i32> &edges_out) const;

    int m_free_triangles_head { -1 };
    int m_free_vertices_head { -1 };

    friend class TriangleCursor;
};




} // namespace Slic3r

#endif // libslic3r_TriangleSelector_hpp_
