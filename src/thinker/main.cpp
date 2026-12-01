// ============================================================================
//  PhantomX-thinker
// ============================================================================
//
//  This executable is a NATS prediction service. It listens for serialized
//  models, converts binary feature-index samples into binary prediction
//  messages, and keeps running until it is told to shut down.
//
//  (NATS is a lightweight messaging system: programs publish messages to named
//  "subjects" and other programs subscribe to those subjects. Think of a
//  subject as a mailbox name. This program never talks to other programs
//  directly; it only reads from and writes to subjects.)
//
//  The process has no runtime defaults. It requires exactly one JSON file:
//
//      PhantomX-thinker runtime-config.json
//
//  Runtime configuration:
//
//      {
//        "nats": {"address": "127.0.0.1", "port": 4222},
//        "subjects": {
//          "input": "phantomx.input",
//          "model": "phantomx.model",
//          "output": "phantomx.predictions",
//          "shutdown": "phantomx.shutdown"
//        },
//        "model": "/path/to/startup-model.bin",
//        "log": "/path/to/phantomx-thinker.log"
//      }
//
//  REQUIRED values (six): nats.address, nats.port, subjects.input,
//  subjects.model, subjects.output and subjects.shutdown. The address and port
//  form the NATS URL `nats://address:port`; subjects are used exactly as
//  supplied.
//
//  OPTIONAL values (both live directly at the JSON root, next to "nats" and
//  "subjects"). Leaving one out, or writing it as null, simply switches the
//  feature off:
//
//    "model"  Path of a file holding a model to load BEFORE the service starts
//             listening for work. The file uses exactly the same layout as a
//             model message (see below). If the file is missing or cannot be
//             loaded, a message is written to the log (std::cerr) and the
//             service carries on WITHOUT a model, exactly as if "model" had
//             not been given; a model signal can still supply one later.
//
//    "log"    Path of a text file that receives everything the program writes
//             to its error stream (std::cerr / std::clog / stderr). If the file
//             can be opened, error output goes there (new text is appended to
//             the end, so restarts never erase old logs). If it cannot be
//             opened, a warning is printed on the normal error stream and the
//             service carries on, still writing to the console.
//
//  Messages the service RECEIVES
//  -----------------------------
//
//  * Model messages (subjects.model) have this exact layout:
//
//        [JSON configuration][serialized boost model]
//
//    Configuration parsing consumes only the first JSON document, leaving the
//    stream positioned at the first byte of the serialized boost model. The
//    optional "model" file in the runtime configuration has this same layout.
//
//  * Input messages (subjects.input) contain:
//
//        uint64_t count
//        int32_t  indexes[count]
//
//  * Shutdown messages (subjects.shutdown) may have any payload, even an
//    empty one. Receiving one is the ONLY way to stop the service with exit
//    status 0.
//
//  Messages the service SENDS
//  --------------------------
//
//  * Output messages (subjects.output) contain:
//
//        uint64_t count
//        repeated count times: uint64_t label.args[8], double weight
//
//    Predictions are sorted by descending weight. Equal-weight predictions
//    use the deterministic label ordering as their tie-breaker.
//
//  How the service behaves
//  -----------------------
//
//  1. Parse the runtime JSON file. Problems found here are reported on the
//     normal error stream and end the program with status 1.
//
//  2. If "log" was given, redirect the error stream into that file. This can
//     only happen after step 1 because the file name comes from the JSON.
//
//  3. Connect to NATS and subscribe to the model, input and shutdown subjects.
//
//  4. If "model" was given, try to load that file. Success means the service
//     starts with a model. Failure is logged and is NOT fatal.
//
//  5. Without a startup model the service starts with "no model" and simply
//     waits. Input samples that arrive while there is no usable model are kept
//     in a queue; they are NOT answered and NOT thrown away. They are answered
//     later, as soon as a model has been loaded successfully.
//
//  6. Every message on the model subject (a "model signal") triggers a load.
//     Models can be replaced any number of times while the service runs. The
//     moment a model signal is taken, the old model is dropped (a model from
//     the startup file included), so no input is ever answered by a model that
//     has been replaced. Inputs wait until the new model has loaded
//     successfully.
//
//  7. If a model signal arrives while an earlier model is still loading, the
//     newer signal OVERRIDES the older one: the older model is discarded as
//     soon as its load step finishes, and the newer model is loaded instead.
//     If a load fails (corrupt message), the service logs the problem, keeps
//     running without a model, and keeps queueing inputs until a good model
//     arrives.
//
//  8. If a model signal (or a shutdown signal) arrives while an input is
//     being processed, the input is abandoned as soon as possible. The code
//     looks for such signals right BEFORE and right AFTER the call to
//     predict(). The prediction call itself runs to completion once it has
//     started, because the predictor offers no way to stop it halfway. An
//     abandoned input is dropped: its result is never published, because it
//     would come from an outdated model or from a service that is stopping.
//
//  9. Exit statuses:
//         0  a message arrived on subjects.shutdown (the only way to get 0)
//         1  anything else: bad runtime JSON, connection or subscription
//            failure, the NATS connection was lost, or publishing a
//            prediction failed
//         2  wrong command-line usage
//
//  Threads and shared state (for readers new to this)
//  --------------------------------------------------
//
//  The NATS library calls our "callback" functions on ITS OWN background
//  threads whenever a message arrives. (A callback is a function we hand to a
//  library so that the library can call us back later.) The main thread does
//  the real work (loading models, predicting). The two sides never touch each
//  other's data directly. Instead they meet in one object, `shared_state`,
//  whose data is protected by a mutex (a lock that lets only one thread in at
//  a time). The callbacks drop things into it, and the main thread sleeps on a
//  condition variable (a "wake me when something happens" bell) until a
//  callback rings it. Nothing in the main loop busy-waits or polls.
//
// ============================================================================

// ---- Headers: each #include pastes in the declarations we rely on ----------

#include <nats/nats.h>  // the NATS C client library (natsConnection, natsMsg, ...)

#include <algorithm>           // std::sort
#include <condition_variable>  // std::condition_variable (the "bell")
#include <cstddef>             // std::size_t
#include <cstdint>             // fixed-size integers such as std::uint64_t
#include <cstdio>              // std::fopen, std::freopen, stderr (C file API)
#include <deque>               // std::deque (queue we can pop from the front)
#include <fstream>             // std::ifstream (reading files)
#include <iostream>            // std::cerr and std::clog (error/log streams)
#include <memory>              // std::unique_ptr, std::make_unique
#include <mutex>               // std::mutex, std::lock_guard, std::unique_lock
#include <optional>            // std::optional ("a value that may be absent")
#include <sstream>             // std::istringstream/ostringstream (in-memory streams)
#include <string>              // std::string
#include <utility>             // std::move, std::pair
#include <vector>              // std::vector

#include <nlohmann/json.hpp>   // JSON parsing library

#include <boost.hpp>           // the boosting MODEL: the class we read a serialized model into and predict with
                               // (<angle brackets> = searched for on the compiler's include paths)
#include <configuration.hpp>   // PhantomX::config

#include "boost.hpp"           // a DIFFERENT file with the same name: the boosting LEARNING ALGORITHM
                               // (the training side). "Quotes" make the compiler look next to this
                               // source file first, which is how it finds this one and not the model header.

// Everything below lives in an anonymous namespace. That keeps these helpers
// private to this file: no other source file can see or collide with them.
namespace {

using json = nlohmann::json;      // shorter name for the JSON type
using PhantomX::boost;            // lets us write `boost` for PhantomX::boost (the boosting MODEL)
using PhantomX::config;           // lets us write `config` for PhantomX::config
using PhantomX::indexes;          // the sorted feature-index vector type

// ----------------------------------------------------------------------------
//  Runtime configuration (the JSON file given on the command line)
// ----------------------------------------------------------------------------

// Plain bundle of the validated values read from the runtime JSON file.
struct runtime_config {
    std::string url;               // "nats://address:port"
    std::string input_subject;     // where input samples arrive
    std::string model_subject;     // where model messages arrive
    std::string output_subject;    // where predictions are published
    std::string shutdown_subject;  // where the stop signal arrives

    // std::optional<T> holds either a T or "nothing". An empty optional means
    // the JSON did not ask for that feature (field absent or null).
    std::optional<std::string> model_file;  // startup model path, if any
    std::optional<std::string> log_file;    // stderr redirect path, if any
};

// Reads an OPTIONAL string member that sits directly at the JSON root.
//
//   * Member absent or null  -> `result` stays empty and true is returned.
//   * Member is a string     -> `result` receives it and true is returned.
//   * Member is anything else (a number, an object, ...) -> false is returned
//     and `error` explains the mistake, because that is a typo in the file
//     rather than a request to switch the feature off.
bool read_optional_path(const json& root, const char* name,
                        std::optional<std::string>& result,
                        std::string& error) {
    // Absent: nothing to do. (`contains` tells us whether the key exists.)
    if (!root.contains(name)) return true;

    // Present: look at the value itself.
    const json& value = root.at(name);

    // Explicit null means "feature off", same as leaving the key out.
    if (value.is_null()) return true;

    // Anything that is neither null nor a string is a configuration mistake.
    if (!value.is_string()) {
        error = std::string("runtime configuration member '") + name +
                "' must be a string or null";
        return false;
    }

    // Good value: remember the path.
    result = value.get<std::string>();
    return true;
}

// Reads and validates the executable's required runtime JSON file. This does
// not connect to NATS; separating validation from networking makes startup
// errors easier to understand.
//
// Returns true on success. On failure it returns false and puts a
// human-readable explanation into `error`.
bool read_runtime_config(const std::string& path,
                         runtime_config& result,
                         std::string& error) {
    // Open the file for reading. `if (!file)` is true when opening failed
    // (missing file, no permission, ...).
    std::ifstream file(path);
    if (!file) {
        error = "cannot open runtime configuration file: " + path;
        return false;
    }

    // Parsing can throw an exception on malformed JSON, so the whole body is
    // wrapped in try/catch. The catch block at the bottom turns any exception
    // into a normal "return false".
    try {
        // Parse the whole file into a JSON tree.
        const json root = json::parse(file);

        // The top level must be an object holding "nats" and "subjects",
        // and both of those must be objects as well.
        if (!root.is_object() || !root.contains("nats") ||
            !root.contains("subjects") || !root.at("nats").is_object() ||
            !root.at("subjects").is_object()) {
            error = "runtime configuration must contain object members 'nats' and 'subjects'";
            return false;
        }

        // Short names for the two sub-objects (references, so nothing is copied).
        const json& nats = root.at("nats");
        const json& subjects = root.at("subjects");

        // Every required member must exist AND have the right JSON type.
        if (!nats.contains("address") || !nats.at("address").is_string() ||
            !nats.contains("port") || !nats.at("port").is_number_integer() ||
            !subjects.contains("input") || !subjects.at("input").is_string() ||
            !subjects.contains("model") || !subjects.at("model").is_string() ||
            !subjects.contains("output") || !subjects.at("output").is_string() ||
            !subjects.contains("shutdown") || !subjects.at("shutdown").is_string()) {
            error = "runtime configuration requires nats.address, nats.port, "
                    "subjects.input, subjects.model, subjects.output, "
                    "and subjects.shutdown";
            return false;
        }

        // A TCP port is a number from 1 to 65535. Read it as a wide integer
        // first so absurd values like 99999999999 are caught, not wrapped.
        const auto port = nats.at("port").get<std::int64_t>();
        if (port < 1 || port > 65535) {
            error = "nats.port must be between 1 and 65535";
            return false;
        }

        // The address must contain something.
        const std::string address = nats.at("address").get<std::string>();
        if (address.empty()) {
            error = "nats.address must not be empty";
            return false;
        }

        // Everything checked: copy the values into the result bundle.
        result.url = "nats://" + address + ":" + std::to_string(port);
        result.input_subject = subjects.at("input").get<std::string>();
        result.model_subject = subjects.at("model").get<std::string>();
        result.output_subject = subjects.at("output").get<std::string>();
        result.shutdown_subject = subjects.at("shutdown").get<std::string>();

        // An empty subject name would make NATS reject the subscription later;
        // catching it here gives a clearer message.
        if (result.input_subject.empty() || result.model_subject.empty() ||
            result.output_subject.empty() || result.shutdown_subject.empty()) {
            error = "NATS subjects must not be empty";
            return false;
        }

        // The two optional root members. Note the names: "model" here is the
        // root-level startup file, not subjects.model (the NATS subject).
        if (!read_optional_path(root, "model", result.model_file, error)) return false;
        if (!read_optional_path(root, "log", result.log_file, error)) return false;

        return true;
    } catch (const std::exception& exception) {
        // json::parse throws for syntax errors; `what()` describes the problem.
        error = std::string("invalid runtime configuration: ") + exception.what();
        return false;
    }
}

// Sends the program's error stream into a file instead of the console.
//
// On success, everything written to std::cerr / std::clog / stderr from now on
// is appended to the file. On failure it returns false with a reason in
// `error`, and the error stream is left exactly as it was (still the console).
bool redirect_stderr(const std::string& path, std::string& error) {
    // Step 1: probe. std::freopen CLOSES the old stream before it tries the
    // new file, so if the file could not be opened we would be left with no
    // error stream at all. Opening the file once ourselves first lets us
    // detect that problem while the console is still intact. Mode "a" means
    // "append": create the file if needed, always write at the end.
    std::FILE* probe = std::fopen(path.c_str(), "a");
    if (probe == nullptr) {
        error = "cannot open log file: " + path;
        return false;
    }
    std::fclose(probe);  // the probe has done its job

    // Step 2: re-attach the C error stream (`stderr`) to the file. std::cerr
    // and std::clog are wired to stderr by default, so they follow it.
    if (std::freopen(path.c_str(), "a", stderr) == nullptr) {
        error = "cannot redirect error output to log file: " + path;
        return false;
    }

    // Step 3: error output is normally unbuffered (every message appears
    // immediately). Make sure that is still true for the file, so a crash
    // cannot swallow the last log lines.
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    return true;
}

// ----------------------------------------------------------------------------
//  Binary helpers (wire formats)
// ----------------------------------------------------------------------------

// Reads one trivially-copyable value (an int, a double, ...) from a binary
// stream. `template <typename T>` means "this works for any type T"; the
// compiler writes a separate copy for each type we use it with.
template <typename T>
bool read_binary(std::istream& stream, T& value) {
    // Copy sizeof(T) raw bytes from the stream straight into the variable.
    stream.read(reinterpret_cast<char*>(&value), sizeof(value));
    // A stream converts to false if the read failed (e.g. not enough bytes).
    return static_cast<bool>(stream);
}

// Appends the raw bytes of one trivially-copyable value to an outgoing payload.
template <typename T>
void append_binary(std::string& output, const T& value) {
    output.append(reinterpret_cast<const char*>(&value), sizeof(value));
}

// Decodes one NATS input payload into the sorted feature-index vector expected
// by boost::thinker. The declared count is checked and trailing bytes are
// rejected so malformed messages cannot be silently accepted.
bool decode_input(const std::string& payload, indexes& sample) {
    // Wrap the payload in a stream so we can read it field by field.
    std::istringstream stream(payload, std::ios::in | std::ios::binary);

    // The first field declares how many int32 indexes follow. The upper limit
    // stops a corrupt count from making us reserve gigabytes of memory.
    std::uint64_t count = 0;
    if (!read_binary(stream, count) || count > 10'000'000) return false;

    // Start from an empty vector and reserve room once, up front.
    sample.clear();
    sample.reserve(static_cast<std::size_t>(count));

    // Read exactly `count` indexes.
    for (std::uint64_t i = 0; i < count; ++i) {
        std::int32_t value = 0;
        // A truncated payload or a negative index is invalid.
        if (!read_binary(stream, value) || value < 0) return false;
        sample.push_back(static_cast<int>(value));
    }

    // A valid payload must contain exactly the declared vector: after the last
    // index the stream must be at its end, with no leftover bytes.
    return stream.peek() == std::char_traits<char>::eof();
}

// Copies the result map into a vector, sorts it by descending score, and
// serializes the sorted labels and weights into the output wire format.
std::string encode_predictions(
    const PhantomX::decision_tree::thinker::result& result) {
    // One prediction is a (label, weight) pair.
    using prediction = std::pair<PhantomX::decision_tree::thinker::label, double>;

    // A map cannot be sorted by value, so copy its entries into a vector.
    std::vector<prediction> predictions;
    predictions.reserve(result.predictions().size());
    for (const auto& entry : result.predictions()) predictions.push_back(entry);

    // Sort with a custom rule (a "lambda", i.e. a small unnamed function):
    // bigger weight first; when weights are equal, smaller label first, which
    // makes the output order fully deterministic.
    std::sort(predictions.begin(), predictions.end(),
              [](const prediction& left, const prediction& right) {
                  if (left.second != right.second) {
                      return left.second > right.second;
                  }
                  return left.first < right.first;
              });

    // Build the output bytes: first the number of predictions...
    std::string output;
    append_binary(output, static_cast<std::uint64_t>(predictions.size()));

    // ...then for each prediction its label arguments followed by its weight.
    // `[label, weight]` unpacks the pair into two named variables.
    for (const auto& [label, weight] : predictions) {
        for (std::uint64_t argument : label.args) append_binary(output, argument);
        append_binary(output, weight);
    }
    return output;
}

// ----------------------------------------------------------------------------
//  The loaded model
// ----------------------------------------------------------------------------

// Everything needed to answer inputs, bundled so it can be created, replaced
// and destroyed as ONE unit.
//
// std::unique_ptr<T> is a smart pointer: it owns a heap object and deletes it
// automatically when the unique_ptr itself disappears, so we never write
// `delete` by hand and cannot leak memory.
//
// The thinker stores non-owning references to the model and the configuration,
// so those two must outlive it. C++ destroys members in the reverse order of
// declaration, which is why `predictor` is declared last: it is destroyed
// first, before the objects it points at.
struct loaded_model {
    std::unique_ptr<config> configuration;
    std::unique_ptr<boost> model;
    std::unique_ptr<PhantomX::boost::thinker> predictor;
};

// Builds a brand-new loaded_model from one payload in the layout
// [JSON configuration][serialized boost model]. The payload may come from a
// NATS model message or from the startup model file. Returns nullptr on
// failure.
//
// Everything is built from scratch instead of being loaded "on top of" the
// previous model, so a corrupt payload can never leave behind a half-updated
// model.
std::unique_ptr<loaded_model> load_model(const std::string& payload) {
    // Loading may throw exceptions (corrupt data, out of memory...). A
    // throwing load must not crash a long-running service, so catch them all.
    try {
        // Wrap the payload in a stream so the parsers can read from it.
        std::istringstream stream(payload, std::ios::in | std::ios::binary);

        // Create the empty bundle that we will fill in step by step.
        auto result = std::make_unique<loaded_model>();

        // The configuration parser consumes only the JSON prefix, leaving the
        // stream at the first byte of the serialized model. The configuration
        // has no default constructor, so it is created straight from the
        // stream. `!*ptr` asks the config whether it is invalid.
        result->configuration = std::make_unique<config>(stream);
        if (!*result->configuration) return nullptr;

        // boost::read() then consumes the remaining serialized model bytes.
        result->model = std::make_unique<boost>();
        if (!result->model->read(stream)) return nullptr;

        // Finally create the predictor that will answer inputs. It keeps
        // references to the model and configuration created above.
        result->predictor = std::make_unique<PhantomX::boost::thinker>(
            *result->model, *result->configuration);
        return result;
    } catch (const std::exception& exception) {
        std::cerr << "model loading threw an exception: " << exception.what() << '\n';
        return nullptr;
    }
}

// Loads the optional startup model from a file. The file has the same layout
// as a model message. This function never ends the program: on any problem it
// writes the reason to std::cerr and returns nullptr, and the caller carries
// on without a model.
std::unique_ptr<loaded_model> load_model_file(const std::string& path) {
    // Open in binary mode so no bytes are altered (matters on Windows).
    std::ifstream file(path, std::ios::in | std::ios::binary);
    if (!file) {
        std::cerr << "startup model file cannot be opened: " << path
                  << "; continuing without a model\n";
        return nullptr;
    }

    // Slurp the entire file into one string: copy everything the file's
    // internal buffer holds into an in-memory stream, then take its text.
    std::ostringstream contents;
    contents << file.rdbuf();

    // Reuse the very same loader that model messages use.
    std::unique_ptr<loaded_model> loaded = load_model(contents.str());
    if (!loaded) {
        std::cerr << "startup model file could not be loaded: " << path
                  << "; continuing without a model\n";
        return nullptr;
    }

    // std::clog is the "informational log" stream; like std::cerr it goes to
    // the error stream and therefore into the log file when one is configured.
    std::clog << "loaded startup model from " << path << '\n';
    return loaded;
}

// ----------------------------------------------------------------------------
//  Shared state: the meeting point between NATS threads and the main thread
// ----------------------------------------------------------------------------

// What the main thread learns when it wakes up. `enum class` is a type whose
// value is exactly one of the listed names.
enum class event_kind {
    shutdown,         // a message arrived on the shutdown subject
    connection_lost,  // the NATS connection was closed for good
    new_model,        // a model signal: `payload` holds the model message
    input             // an input sample: `payload` holds the input message
};

// One thing for the main thread to do.
struct event {
    event_kind kind;
    std::string payload;  // only used by new_model and input
};

// All data shared between the NATS callback threads and the main thread.
// Every member function takes the mutex, so callers never need to lock.
class shared_state {
public:
    // --- Called by NATS callback threads (they only DROP things off) -------

    // Stores a model message. If an older model message is still waiting to be
    // picked up, it is overwritten: the newest signal always wins.
    void post_model(std::string payload) {
        {
            // lock_guard locks the mutex now and unlocks it automatically when
            // the surrounding braces end, even if an exception happens.
            std::lock_guard<std::mutex> lock(mutex_);
            pending_model_ = std::move(payload);  // replaces any older one
        }
        // Ring the bell AFTER unlocking so the woken thread can grab the lock
        // right away.
        wake_.notify_one();
    }

    // Queues an input sample (oldest first).
    void post_input(std::string payload) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            inputs_.push_back(std::move(payload));  // goes to the back of the line
        }
        wake_.notify_one();
    }

    // Records that a shutdown was requested.
    void post_shutdown() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            shutdown_ = true;
        }
        wake_.notify_one();
    }

    // Records that the NATS connection is gone for good.
    void post_connection_closed() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            connection_closed_ = true;
        }
        wake_.notify_one();
    }

    // --- Called by the main thread -----------------------------------------

    // Sleeps until there is something to do, then returns it.
    //
    // `model_ready` says whether a usable model exists right now. Inputs are
    // only handed out when it is true; otherwise they stay queued, which is
    // exactly how "inputs wait for the model" is implemented.
    //
    // When several things are waiting, the order of importance is:
    //   shutdown  >  connection lost  >  new model  >  input
    // so urgent signals are never stuck behind a long queue of inputs.
    event wait_for_event(bool model_ready) {
        // unique_lock is like lock_guard but can be released temporarily,
        // which condition_variable::wait needs to do while sleeping.
        std::unique_lock<std::mutex> lock(mutex_);

        // Sleep until the lambda returns true. While asleep the mutex is
        // released so callbacks can add work; on every wake-up the lambda is
        // re-checked (this also protects against "spurious" wake-ups).
        wake_.wait(lock, [&] {
            return shutdown_ || connection_closed_ || pending_model_.has_value() ||
                   (model_ready && !inputs_.empty());
        });

        // Something is ready. Hand out the most important thing first.
        if (shutdown_) return {event_kind::shutdown, {}};
        if (connection_closed_) return {event_kind::connection_lost, {}};
        if (pending_model_.has_value()) {
            // Move the payload out (cheap, no copy) and mark nothing pending.
            event result{event_kind::new_model, std::move(*pending_model_)};
            pending_model_.reset();
            return result;
        }
        // Otherwise the wake-up was caused by a queued input: take the oldest.
        event result{event_kind::input, std::move(inputs_.front())};
        inputs_.pop_front();
        return result;
    }

    // True if something more important than the current work has shown up:
    // a shutdown, a lost connection, or a NEWER model signal. The main thread
    // asks this before and after the slow steps so it can abandon work early.
    // It does not remove anything; wait_for_event() does that afterwards.
    bool interrupted() {
        std::lock_guard<std::mutex> lock(mutex_);
        return shutdown_ || connection_closed_ || pending_model_.has_value();
    }

private:
    std::mutex mutex_;                          // protects every member below
    std::condition_variable wake_;              // the "something happened" bell
    std::optional<std::string> pending_model_;  // newest unprocessed model message
    std::deque<std::string> inputs_;            // input samples waiting their turn
    bool shutdown_ = false;                     // shutdown message seen?
    bool connection_closed_ = false;            // connection permanently lost?
};

// ----------------------------------------------------------------------------
//  NATS callbacks (run on NATS library threads, so they must stay tiny)
// ----------------------------------------------------------------------------

// Copies a NATS message body into an std::string we own. The message itself
// belongs to the NATS library and is destroyed by the callbacks below.
std::string copy_payload(natsMsg* message) {
    const char* data = natsMsg_GetData(message);
    const int length = natsMsg_GetDataLength(message);
    // An empty body gives an empty string.
    if (data == nullptr || length <= 0) return {};
    return std::string(data, static_cast<std::size_t>(length));
}

// Called by NATS for every message on the model subject. `closure` is the
// pointer we handed to NATS when subscribing: it is our shared_state. The
// unnamed parameters (connection, subscription) are ones we do not need.
void on_model_message(natsConnection*, natsSubscription*, natsMsg* message, void* closure) {
    static_cast<shared_state*>(closure)->post_model(copy_payload(message));
    natsMsg_Destroy(message);  // we own the message now; free it when done
}

// Called by NATS for every message on the input subject.
void on_input_message(natsConnection*, natsSubscription*, natsMsg* message, void* closure) {
    static_cast<shared_state*>(closure)->post_input(copy_payload(message));
    natsMsg_Destroy(message);
}

// Called by NATS for every message on the shutdown subject.
void on_shutdown_message(natsConnection*, natsSubscription*, natsMsg* message, void* closure) {
    static_cast<shared_state*>(closure)->post_shutdown();  // payload is ignored
    natsMsg_Destroy(message);
}

// Called by NATS once the connection is closed for good (for example after it
// ran out of reconnection attempts). Without this, the main thread would sleep
// forever on a dead connection.
void on_connection_closed(natsConnection*, void* closure) {
    static_cast<shared_state*>(closure)->post_connection_closed();
}

// ----------------------------------------------------------------------------
//  NATS setup
// ----------------------------------------------------------------------------

// Owns the NATS objects so that EVERY way out of the program (early error or
// normal shutdown) cleans them up automatically in the destructor (the special
// function C++ runs when an object goes out of scope). Destroying a null
// pointer is harmless in the NATS API, so half-built sets are fine.
struct nats_resources {
    natsConnection* connection = nullptr;
    natsSubscription* model = nullptr;
    natsSubscription* input = nullptr;
    natsSubscription* shutdown = nullptr;

    // Copying would lead to double cleanup, so copying is forbidden.
    nats_resources() = default;
    nats_resources(const nats_resources&) = delete;
    nats_resources& operator=(const nats_resources&) = delete;

    ~nats_resources() {
        // Close first so no more callbacks can start, then free everything.
        if (connection != nullptr) natsConnection_Close(connection);
        natsSubscription_Destroy(model);
        natsSubscription_Destroy(input);
        natsSubscription_Destroy(shutdown);
        natsConnection_Destroy(connection);
    }
};

// Creates one callback subscription: "call `handler` for every message on
// `subject`". Returns false (after printing why) on failure.
bool subscribe(natsConnection* connection, natsSubscription*& subscription,
               const std::string& subject, natsMsgHandler handler,
               shared_state& state, const char* what) {
    // `&state` becomes the `closure` argument the callback receives later.
    const natsStatus status = natsConnection_Subscribe(
        &subscription, connection, subject.c_str(), handler, &state);
    if (status != NATS_OK) {
        std::cerr << what << " subscription failed: " << natsStatus_GetText(status) << '\n';
        return false;
    }
    return true;
}

// Connects to NATS and subscribes to the three incoming subjects. Only call
// this after the whole runtime configuration has been checked.
bool connect_and_subscribe(const runtime_config& settings, shared_state& state,
                           nats_resources& nats) {
    // Connection options let us register the "connection closed" callback.
    // Each step runs only if the previous one succeeded (status still NATS_OK).
    natsOptions* options = nullptr;
    natsStatus status = natsOptions_Create(&options);
    if (status == NATS_OK) status = natsOptions_SetURL(options, settings.url.c_str());
    if (status == NATS_OK) status = natsOptions_SetClosedCB(options, on_connection_closed, &state);
    if (status == NATS_OK) status = natsConnection_Connect(&nats.connection, options);
    natsOptions_Destroy(options);  // the options object is no longer needed
    if (status != NATS_OK) {
        std::cerr << "NATS connection failed: " << natsStatus_GetText(status) << '\n';
        return false;
    }

    // `&&` stops at the first failure, so we never subscribe after an error.
    return subscribe(nats.connection, nats.model, settings.model_subject,
                     on_model_message, state, "model") &&
           subscribe(nats.connection, nats.input, settings.input_subject,
                     on_input_message, state, "input") &&
           subscribe(nats.connection, nats.shutdown, settings.shutdown_subject,
                     on_shutdown_message, state, "shutdown");
}

// ----------------------------------------------------------------------------
//  Processing
// ----------------------------------------------------------------------------

// Answers ONE input sample with the given model.
//
// Returns false only when publishing failed, which is fatal for the service.
// It returns true when the sample was answered, was malformed, or was
// abandoned because a newer signal arrived; none of those stop the service.
bool process_input(const std::string& payload, loaded_model& active,
                   shared_state& state, natsConnection* connection,
                   const std::string& output_subject) {
    // Reject malformed input without invoking the predictor or publishing
    // a partial result. The service keeps running.
    indexes sample;
    if (!decode_input(payload, sample)) {
        std::cerr << "discarded malformed input sample\n";
        return true;
    }

    // Interruption point 1 (BEFORE predict): do not even start if a model
    // signal or shutdown is already waiting.
    if (state.interrupted()) {
        std::cerr << "abandoned an input before predicting: newer signal arrived\n";
        return true;
    }

    // The slow step. Once it starts it cannot be stopped from outside.
    const auto predictions = active.predictor->predict(sample);

    // Interruption point 2 (AFTER predict): a signal that arrived while we
    // were thinking means this result is outdated (or we are shutting down),
    // so it is dropped instead of being encoded and published.
    if (state.interrupted()) {
        std::cerr << "abandoned an input after predicting: newer signal arrived\n";
        return true;
    }

    // Turn the result into bytes. Keep `output` alive through Publish and
    // Flush because it is the complete message body sent to NATS.
    const std::string output = encode_predictions(predictions);

    // Publish queues the message locally; Flush waits until the NATS server
    // has really received it, so failures show up here and not later.
    natsStatus status = natsConnection_Publish(
        connection, output_subject.c_str(), output.data(),
        static_cast<int>(output.size()));
    if (status == NATS_OK) status = natsConnection_Flush(connection);
    if (status != NATS_OK) {
        std::cerr << "failed to publish prediction: " << natsStatus_GetText(status) << '\n';
        return false;
    }
    return true;
}

// The main loop. Returns the process exit status (see the header comment).
// `initial` is the model preloaded from the optional startup file, or an empty
// pointer when there is none.
int serve(const runtime_config& settings, shared_state& state,
          natsConnection* connection, std::unique_ptr<loaded_model> initial) {
    // The model currently in use. Starts as the startup model (or nothing).
    // Ownership moves from `initial` into `current`.
    //
    // If a model signal arrived while the startup file was loading, nothing
    // special is needed: wait_for_event() always hands out a pending model
    // BEFORE any input, so the loop below drops this startup model and loads
    // the newer one before a single input is answered.
    std::unique_ptr<loaded_model> current = std::move(initial);

    // Loop forever; the only ways out are the `return` statements below.
    for (;;) {
        // Sleep until something needs doing. Inputs are only handed out while
        // a model exists (`current != nullptr`); otherwise they simply wait in
        // the queue.
        event next = state.wait_for_event(current != nullptr);

        switch (next.kind) {
            case event_kind::shutdown:
                return 0;  // the one and only exit with status 0

            case event_kind::connection_lost:
                std::cerr << "NATS connection was closed\n";
                return 1;

            case event_kind::new_model: {
                // Drop the old model immediately. From now on inputs wait,
                // even if this load fails.
                current.reset();

                // Do the (slow, uninterruptible) load.
                std::unique_ptr<loaded_model> candidate = load_model(next.payload);
                if (!candidate) {
                    std::cerr << "received model could not be loaded; waiting for another\n";
                    break;  // leave the switch; `current` stays empty
                }

                // Loading cannot be interrupted halfway, so check afterwards:
                // if a newer model signal (or shutdown) came in meanwhile,
                // this model is already outdated. Throw it away; the next trip
                // around the loop picks up the newer signal.
                if (state.interrupted()) {
                    std::cerr << "discarded a freshly loaded model: newer signal arrived\n";
                    break;
                }

                // The load succeeded and nothing newer is waiting: use it.
                current = std::move(candidate);
                break;
            }

            case event_kind::input:
                // `*current` is safe here because wait_for_event() only
                // returns an input when a model exists.
                if (!process_input(next.payload, *current, state, connection,
                                   settings.output_subject)) {
                    return 1;  // publishing failed: fatal
                }
                break;
        }
    }
}

} // namespace

int main(int argc, char* argv[]) {
    // Deployment-specific addresses and subjects must come from the supplied
    // JSON file. Refuse both missing and extra command-line arguments.
    // (argv[0] is the program name, so exactly one real argument means argc==2.)
    if (argc != 2) {
        std::cerr << "usage: PhantomX-thinker <runtime-config.json>\n";
        return 2;
    }

    // Step 1: read and validate the runtime JSON. Errors here still go to the
    // normal console because the log file name is not known yet.
    runtime_config settings;
    std::string error;
    if (!read_runtime_config(argv[1], settings, error)) {
        std::cerr << error << '\n';
        return 1;
    }

    // Step 2: optional log redirect. A failure is only a warning; because the
    // redirect leaves stderr untouched when it fails, the warning is still
    // visible on the console.
    if (settings.log_file) {
        std::string log_error;
        if (!redirect_stderr(*settings.log_file, log_error)) {
            std::cerr << "warning: " << log_error
                      << "; continuing with the normal error output\n";
        }
    }

    // Declaration order matters: locals are destroyed in reverse order, so
    // `nats` (which stops all callbacks) is cleaned up BEFORE `state`, which
    // the callbacks use. That way no callback can touch a destroyed object.
    shared_state state;
    nats_resources nats;

    // Step 3: connect only after the complete runtime configuration has been
    // checked. Connecting BEFORE the startup model is loaded means inputs that
    // arrive during a slow load are queued instead of being lost.
    if (!connect_and_subscribe(settings, state, nats)) return 1;

    // Step 4: optional startup model. Failure is logged inside
    // load_model_file() and leaves `initial` empty; it never stops the program.
    std::unique_ptr<loaded_model> initial;
    if (settings.model_file) initial = load_model_file(*settings.model_file);

    // Step 5: run until a shutdown message (status 0) or a fatal error
    // (status 1). Returning from main destroys `nats` and `state` as described
    // above.
    return serve(settings, state, nats.connection, std::move(initial));
}
