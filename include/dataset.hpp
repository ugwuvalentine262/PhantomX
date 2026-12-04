// ============================================================================
//  dataset.hpp
// ============================================================================
//
//  Defines the static and dynamic halves of a dataset in one public API:
//
//    Dataset::schema  - feature groups, label groups, target arguments, and
//                       the goal identifier.
//    Dataset::samples - validated records interpreted using a schema.
//
//  The validation and indexing rules are unchanged from the former
//  the former configuration and dataset implementations.
// ============================================================================

#ifndef DATASET_HPP
#define DATASET_HPP

#include <cstddef>
#include <cstdint>
#include <istream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include <indexes.hpp>

namespace PhantomX::Dataset {

// ----------------------------------------------------------------------------
// ValidationError
//
// Exception type used for all semantic (structural/value) validation
// failures during schema loading. Derives from std::runtime_error so
// callers that already catch std::runtime_error do not need to change.
//
// Note: it is thrown and caught INSIDE the `schema` constructor; it
// never propagates out of it. It is exposed so that the validation helpers
// in schema.cpp (and any tests of them) can share one type.
// ----------------------------------------------------------------------------
class ValidationError : public std::runtime_error {
public:

    // Constructs a ValidationError carrying the specified human-readable
    // message.
    explicit ValidationError(const std::string& message)
        : std::runtime_error(message) {}
};

// ----------------------------------------------------------------------------
// schema
//
// Holds the feature grouping of "x" (features) and "y" (labels) attributes,
// plus the `args` table that maps each logical target group to a sequence of
// "y" keys.
// ----------------------------------------------------------------------------
struct schema {

    // ------------------------------------------------------------------------
    // group
    //
    // One entry of "x" or "y": the sorted integers of the array and the
    // 64-bit FNV-1a hash of the corresponding key (the key string itself is
    // not kept, to save space and because only the hash and indices are
    // needed downstream).
    //
    // Portability note: the hash is a standard 64-bit FNV-1a (offset basis
    // 14695981039346656037, prime 1099511628211, bytes read as unsigned
    // char), implemented privately in schema.cpp. It is fully
    // specified and uses a fixed width, so the same key always produces the
    // same hash on every platform and in every run.
    // Group order, and therefore the IDs returned by `id()`, depends only on
    // the set of keys. IDs are still NOT stable across configurations that
    // have different key sets.
    // ------------------------------------------------------------------------
    struct group {

        // The attribute/label indices that make up this group.
        // Sorted ascending, contains no repeats.
        indexes indexes;

        // 64-bit FNV-1a hash of the group's key (see above). Used for
        // ordering and for equality/lookup; the key string itself is
        // discarded.
        std::uint64_t hash;

    public:

        // Orders groups by hash. This is the ordering used to keep
        // `schema::x` / `schema::y` sorted, which in turn is
        // what makes `id()` a binary search.
        bool operator<(const group& g) const {
            return hash < g.hash;
        }
    };

    // ------------------------------------------------------------------------
    // Public type aliases
    // ------------------------------------------------------------------------

    // The sorted collection of feature groups.
    using groups = std::vector<group>;

    // The `args` table: for each logical target group, the ordered list of
    // indices into the sorted "y" vector that derive that target.
    using args_space = std::vector<indexes>;

    // ------------------------------------------------------------------------
    // Limits
    // ------------------------------------------------------------------------

    // Maximum number of keys (groups) allowed in "y". The last uint16 value,
    // 0xffff (65535), is reserved by samples::sample::y as the "no target"
    // sentinel, so real label IDs may only occupy positions 0 .. 65534.
    static constexpr std::size_t max_y_groups = 65535;

    // Maximum number of inner arrays allowed in "args".
    static constexpr std::size_t max_args = 8;

    // ------------------------------------------------------------------------
    // State
    // ------------------------------------------------------------------------

    // Grouping of "x" and "y" attributes/labels into logical features.
    // Both are sorted by hash. Both are empty if loading failed.
    groups x, y;

    // Indices into the sorted `y`. Empty if loading failed.
    args_space args;

    // Identifier of the target goal described by this schema. The
    // learner reads it from the schema; it is not duplicated in the
    // serialized boost model.
    std::uint64_t goal_id = 0;

public:

    // ------------------------------------------------------------------------
    // Lookup
    // ------------------------------------------------------------------------

    // Gets the 16-bit ID of the key `_key` in `y`, or std::nullopt if `y`
    // has no such key.
    //
    // The key is hashed with the same 64-bit FNV-1a hash that is stored in
    // `group::hash` (an implementation detail of schema.cpp) and
    // looked up by binary search in the
    // hash-sorted `y` vector. Since the key strings are not retained, a
    // key is identified by its hash alone; collisions within "y" are
    // rejected at load time, so the match is unambiguous within a given
    // schema. Callers are expected to pass only keys that are known
    // to belong to "y" (the nullopt result is a safety net, not a way to
    // test membership of arbitrary strings).
    //
    // The ID is the group's position in the hash-sorted `y` vector. It is
    // stable for a given schema but NOT across configurations
    // (inserting a key can renumber existing keys). Because `y` is limited
    // to `max_y_groups` entries at load time, the position always fits in
    // 16 bits.
    //
    // Returns std::nullopt if the key is not present (which includes the
    // case of an invalid, empty schema). Never throws.
    std::optional<std::uint16_t> id(const std::string& _key) const noexcept;

    // ------------------------------------------------------------------------
    // Validity
    // ------------------------------------------------------------------------

    // Explicit boolean conversion. Returns true iff `x`, `y` and `args` are
    // ALL non-empty; returns false if any of them is empty.
    //
    // Since a successful load always produces three non-empty members, and a
    // failed load clears all three, this is equivalent to "the constructor
    // succeeded". Being `explicit`, it works in conditions (`if (cfg)`,
    // `!cfg`) and with static_cast<bool>, but does not silently convert to
    // bool/int in other contexts.
    //
    // Never throws.
    explicit operator bool() const noexcept;

    // ------------------------------------------------------------------------
    // Construction
    // ------------------------------------------------------------------------

    // Constructor.
    //
    // Loads the features schema from the specified istream object.
    // Reads a JSON document from the istream, parses it with nlohmann/json,
    // and validates it against the following structure:
    //
    //   {
    //     "x":    { "<key>": [non-negative integers, at least one], ... },
    //     "y":    { "<key>": [non-negative integers, at least one], ... },
    //     "args": [ ["<key in y>", ...], ... ],
    //     "goal_id": <unsigned 64-bit integer>
    //   }
    //
    // Extra root-level keys are allowed and ignored.
    //
    // Validation rules:
    //
    //   - The root is a JSON object containing "x", "y", "args", and
    //     "goal_id".
    //   - "x" and "y" are non-empty JSON objects. Each value is a non-empty
    //     array of integers.
    //   - Integers must lie in [0, INT_MAX] and must not repeat within one
    //     array. Booleans, null, strings and floating-point numbers are
    //     rejected.
    //   - "x" and "y" are stored as `groups` sorted by key hash; the key
    //     string itself is discarded and each group's integers are sorted
    //     ascending.
    //   - "y" has at most `max_y_groups` (65535) keys, leaving ID 0xffff
    //     reserved for samples::sample::y's absent-target sentinel.
    //   - Hash collisions (equal 64-bit FNV-1a hashes) between keys of the
    //     same object are rejected.
    //   - "x" and "y" share no keys (they are mutually exclusive).
    //   - "args" is a non-empty array with at most `max_args` (8) elements.
    //     Each element is a non-empty array of strings; every string must be
    //     a key of "y" (a key of "x" is reported with a specific message),
    //     and a string must not repeat within one inner array (repeats
    //     across different inner arrays are allowed).
    //   - "goal_id" is a non-negative integer representable by uint64_t.
    //   - "args" is stored as `args_space` holding indices into the sorted
    //     "y" vector, in the order written. (Its stored data is not used
    //     further by this class.)
    //
    // Not detected: a key repeated within one JSON object. The JSON parser
    // keeps only the last occurrence, so the earlier ones are silently
    // dropped before validation sees them.
    //
    // Error handling:
    //
    //   - This constructor never throws. All failures are caught inside it:
    //     I/O errors, malformed JSON, validation failures (ValidationError),
    //     any other nlohmann::json or std::exception, and any non-standard
    //     exception.
    //   - Each failure writes one diagnostic line to `std::cerr`.
    //   - On failure, `x`, `y` and `args` are all cleared, so
    //     `operator bool()` returns false.
    schema(std::istream& _is);

    // Default construction is deleted: a schema must always be
    // constructed from a JSON document. (Note that a schema built
    // from an invalid document still exists, but is empty and tests false;
    // check `operator bool()` after construction.)
    schema() = delete;
};

// ----------------------------------------------------------------------------
// samples
//
// The in-memory collection of training samples plus their uncertainties and
// targets. Loading is delegated to the constructor; everything afterwards is
// read-only access.
// ----------------------------------------------------------------------------
struct samples {

    // ------------------------------------------------------------------------
    // sample
    //
    // A single training example: its certainty, the attribute indices that
    // describe it, and its (up to eight) packed target codes.
    // ------------------------------------------------------------------------
    struct sample {

        // The certainty of this sample, in the half-open interval (0, 1].
        //
        // The loader guarantees the range for every sample it produces.
        // The default of 1.0 (maximum certainty) only matters for a
        // `sample` constructed by hand.
        double certainty = 1.0;

        // The attribute indices describing this sample.
        indexes x;

        // The target codes, one per goal. A slot left at the sentinel
        // value `0xffff` means "no target for this goal".
        //
        // The array is fixed at eight slots, so at most eight goals are
        // supported per sample (the configuration is responsible for
        // keeping its goal count within that limit). Each code is a
        // `schema::id()` result, a 16-bit index into the configuration's
        // sorted "y", with `0xffff` reserved as the "absent" sentinel.
        // Slots beyond the configuration's goal count therefore keep the
        // sentinel value.
        uint16_t y[8] = {
            0xffff, 0xffff, 0xffff, 0xffff,
            0xffff, 0xffff, 0xffff, 0xffff
        };
    };

    // ------------------------------------------------------------------------
    // State
    // ------------------------------------------------------------------------

    // The samples that make up the samples. Empty if (and only if) the
    // samples is not valid.
    std::vector<sample> instances;

public:

    // ------------------------------------------------------------------------
    // Validity
    // ------------------------------------------------------------------------

    // Boolean type-cast operator. Returns true iff the samples is not
    // empty. Because the constructor empties the samples whenever loading
    // fails, this is equivalent to "the samples was loaded successfully".
    operator bool() const;

    // ------------------------------------------------------------------------
    // Access
    // ------------------------------------------------------------------------

    // Index operator. Returns a reference to the sample at the specified
    // index. The index is bounds-checked: an out-of-range index throws
    // `std::out_of_range`.
    const sample& operator[](std::size_t _index) const;

    // Gets the number of samples in the samples.
    size_t size() const;

    // ------------------------------------------------------------------------
    // Construction
    // ------------------------------------------------------------------------

    // Constructor.
    //
    // Loads the samples from the specified input-stream object, with
    // respect to the specified configuration. The configuration supplies
    // the number of labels every entry must carry and the mapping from raw
    // label keys to `sample::y` target codes.
    //
    // The stream is taken by reference, so the caller's stream position
    // reflects what was consumed (the whole stream is read).
    //
    // ValidationError is thrown internally for invalid input, caught by the
    // constructor, and reported on `std::cerr`. If loading fails, whether at
    // the very start or halfway through, the samples is left empty, so
    // `operator bool()` returns false. No exception escapes the constructor.
    samples(std::istream& _is, const schema& _schema);

    // Default construction is deleted: a samples must always come from a
    // stream, so an unloaded instance is never a legal state to have.
    samples() = delete;
};

} // namespace PhantomX::Dataset

#endif // DATASET_HPP
