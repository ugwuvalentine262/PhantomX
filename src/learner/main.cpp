// ============================================================================
//  PhantomX-learner CLI
// ============================================================================
//
//  This executable deliberately has no runtime defaults. It requires one JSON
//  runtime configuration and supports two modes: offline files and online NATS.
//  Learner hyperparameters must all be present and may be numeric or "default".
//
//  Offline model files contain only a serialized boost. Online messages use
//  [configuration JSON][dataset JSON] on input and
//  [configuration JSON][serialized boost] on output.
//
//  The runtime hyperparameter object contains all six keys:
//
//      "hyperparameters": {
//          "max_features": number | "default",
//          "min_samples_leaf": number | "default",
//          "min_samples_split": number | "default",
//          "growth_rate": number | "default",
//          "max_population": number | "default",
//          "min_accuracy": number | "default"
//      }
//
//  Offline mode requires `config` and `model`. `trainset` and `testset` are
//  optional, but at least one must be present. Without a testset, the report
//  fields `tests_accuracy`, `tests_size`, and `tests_misclassified` are null.
//  Online mode requires `nats`, `subjects`, and `retry`; `retry` contains
//  positive `attempts` and non-negative `delay_ms`. Only one dataset can be
//  active, and callbacks drop datasets received while one is active or queued.
//
//  The data configuration file used by either mode is a different JSON
//  document. It must contain x, y, args, and goal_id. The learner does not
//  invent a goal number: goal_id is read from that data configuration and is
//  carried with the configuration when an online model is published.
//
//  --------------------------------------------------------------------------
//  JSON TEMPLATES
//  --------------------------------------------------------------------------
//
//  These are templates only. They are intentionally kept in this comment so
//  this one source file documents the complete command-line contract without
//  creating extra configuration files in the repository.
//
//  OFFLINE RUNTIME CONFIGURATION:
//
//  {
//    "mode": "offline",
//    "config": "configuration.json",
//    "trainset": "trainset.json",
//    "testset": "testset.json",
//    "model": "model.bin",
//    "hyperparameters": {
//      "max_features": "default",
//      "min_samples_leaf": "default",
//      "min_samples_split": "default",
//      "growth_rate": "default",
//      "max_population": "default",
//      "min_accuracy": "default"
//    },
//    "log": null,
//    "report": null
//  }
//
//  ONLINE RUNTIME CONFIGURATION:
//
//  {
//    "mode": "online",
//    "nats": {"address": "127.0.0.1", "port": 4222},
//    "subjects": {
//      "dataset_host": "phantomx.dataset",
//      "model_host": "phantomx.model",
//      "shutdown": "phantomx.shutdown"
//    },
//    "retry": {"delay_ms": 1000, "attempts": 5},
//    "hyperparameters": {
//      "max_features": "default",
//      "min_samples_leaf": "default",
//      "min_samples_split": "default",
//      "growth_rate": "default",
//      "max_population": 20,
//      "min_accuracy": 0.95
//    },
//    "log": null
//  }
//
//  DATA CONFIGURATION USED BY OFFLINE FILES AND ONLINE DATASET MESSAGES:
//
//  {
//    "goal_id": 0,
//    "x": {"feature_group": [0]},
//    "y": {"label_group": [0]},
//    "args": [["label_group"]]
//  }
//
//  A JSON null may be used instead of the optional runtime fields `trainset`,
//  `testset`, `log`, or `report`. Offline mode still requires at least one of
//  trainset and testset. In the data configuration, goal_id is required.
//
// ============================================================================

#include <nats/nats.h> // C client API used by online mode.

#include <chrono>              // Sleeping between NATS connection attempts.
#include <condition_variable>  // Waking the main thread when a callback posts work.
#include <cstdint>             // Fixed-width integers used by the JSON protocol.
#include <cstdio>              // fopen/freopen for stderr redirection.
#include <fstream>              // Reading and writing files.
#include <iostream>             // cerr, clog, and cout.
#include <memory>               // unique_ptr for lifetime-safe model ownership.
#include <mutex>                // Protecting state shared with NATS callbacks.
#include <optional>             // Representing optional JSON fields and messages.
#include <sstream>              // Treating a message or model as an in-memory stream.
#include <string>               // Text paths, errors, and NATS payloads.
#include <thread>               // Sleeping during connection retries.
#include <utility>              // pair and move.

#include <nlohmann/json.hpp> // Header-only JSON parser used for both schemas.

#include <boost.hpp>         // The trained model and its binary read/write API.
#include <configuration.hpp> // The feature/label mapping and goal_id.
#include <dataset.hpp>       // The validated training and testing samples.

#include "boost.hpp"         // The learner declaration; quotes select src/learner.

namespace {

using json = nlohmann::json; // Short name used throughout this file.
using PhantomX::boost;        // The model type, not boost::learner.
using PhantomX::config;       // Alias for PhantomX::configuration.
using PhantomX::dataset;      // The validated sample collection.

// A strongly typed choice prevents accidental use of arbitrary mode strings
// after the runtime JSON has been validated.
enum class mode { offline, online };

// JSON values are retained until a learner exists, so the literal "default"
// can be distinguished from a numeric override.
struct hyperparameters {
    // Each member is either the JSON string "default" or a numeric JSON
    // value. Keeping the original JSON value lets application code decide
    // whether it should call a learner setter.
    json max_features, min_samples_leaf, min_samples_split;
    json growth_rate, max_population, min_accuracy;
};

struct runtime_config {
    // This structure is the validated, typed representation of the runtime
    // JSON. After parsing, the rest of the program does not inspect JSON
    // fields directly; it uses these members instead.
    mode selected_mode{};
    hyperparameters parameters;
    std::string configuration_file;
    std::optional<std::string> trainset_file, testset_file, report_file;
    std::string model_file;
    std::string nats_url, dataset_subject, model_subject, shutdown_subject;
    std::uint64_t retry_delay_ms = 0, retry_attempts = 0;
    std::optional<std::string> log_file;
};

bool read_required_string(const json& object, const char* name,
                          std::string& result, std::string& error) {
    // Look up a required member in `object`.
    // `name` is the JSON key and `result` receives the validated string.
    // Paths and NATS subjects are required to be non-empty strings. Keeping
    // this check in one helper makes offline and online validation consistent.
    if (!object.contains(name) || !object.at(name).is_string() ||
        object.at(name).get<std::string>().empty()) {
        error = std::string("required string '") + name + "' is missing or empty";
        return false;
    }
    result = object.at(name).get<std::string>();
    return true;
}

bool read_optional_string(const json& object, const char* name,
                          std::optional<std::string>& result,
                          std::string& error) {
    // Optional fields have three accepted states: absent, explicit null, or a
    // non-empty string. All other JSON types are rejected as typos.
    // An omitted field and an explicit JSON null both disable the optional
    // feature. Any other type is a configuration error, not "feature off".
    if (!object.contains(name) || object.at(name).is_null()) return true;
    if (!object.at(name).is_string()) {
        error = std::string("'") + name + "' must be a string or null";
        return false;
    }
    result = object.at(name).get<std::string>();
    if (result->empty()) {
        error = std::string("'") + name + "' must not be empty";
        return false;
    }
    return true;
}

bool read_uint64(const json& object, const char* name, std::uint64_t& result,
                 std::string& error, bool positive = false) {
    // Read an integer without allowing signed negatives to wrap into huge
    // unsigned values. `positive` adds the separate non-zero requirement used
    // by retry.attempts and the NATS port.
    // JSON has signed and unsigned integer representations. Handle both
    // explicitly so negative retry counts and ports cannot wrap around.
    if (!object.contains(name) || !object.at(name).is_number_integer()) {
        error = std::string("'") + name + "' must be an integer";
        return false;
    }
    const json& value = object.at(name);
    if (value.is_number_unsigned()) result = value.get<std::uint64_t>();
    else {
        const auto signed_value = value.get<std::int64_t>();
        if (signed_value < 0) {
            error = std::string("'") + name + "' must not be negative";
            return false;
        }
        result = static_cast<std::uint64_t>(signed_value);
    }
    if (positive && result == 0) {
        error = std::string("'") + name + "' must be greater than zero";
        return false;
    }
    return true;
}

bool read_runtime_config(const std::string& path, runtime_config& result,
                         std::string& error) {
    // This is the single entry point for runtime JSON validation. It performs
    // no training and no networking; callers can safely invoke it first and
    // only start side effects after it returns true.
    // Parse the entire runtime document before opening files or connecting to
    // NATS. This keeps configuration errors deterministic and side-effect free.
    std::ifstream file(path);
    if (!file) { error = "cannot open runtime configuration file: " + path; return false; }
    try {
        const json root = json::parse(file);
        if (!root.is_object() || !root.contains("mode") ||
            !root.at("mode").is_string()) {
            error = "runtime configuration requires string field 'mode'"; return false;
        }
        const std::string mode_name = root.at("mode").get<std::string>();
        if (mode_name == "offline") result.selected_mode = mode::offline;
        else if (mode_name == "online") result.selected_mode = mode::online;
        else { error = "'mode' must be either 'offline' or 'online'"; return false; }

        if (!root.contains("hyperparameters") || !root.at("hyperparameters").is_object()) {
            error = "'hyperparameters' must be an object"; return false;
        }
        const json& values = root.at("hyperparameters");
        const char* names[] = {"max_features", "min_samples_leaf", "min_samples_split",
                               "growth_rate", "max_population", "min_accuracy"};
        for (const char* name : names) {
            if (!values.contains(name)) {
                error = std::string("hyperparameter '") + name + "' is missing";
                return false;
            }
            const json& value = values.at(name);
            if (!((value.is_string() && value.get<std::string>() == "default") ||
                  value.is_number())) {
                error = std::string("hyperparameter '") + name +
                        "' must be a number or the string 'default'"; return false;
            }
        }
        result.parameters.max_features = values["max_features"];
        result.parameters.min_samples_leaf = values["min_samples_leaf"];
        result.parameters.min_samples_split = values["min_samples_split"];
        result.parameters.growth_rate = values["growth_rate"];
        result.parameters.max_population = values["max_population"];
        result.parameters.min_accuracy = values["min_accuracy"];
        if (!read_optional_string(root, "log", result.log_file, error)) return false;

        if (result.selected_mode == mode::offline) {
            // Offline always has a configuration path and a model path. A
            // trainset is optional because this executable can be used only to
            // evaluate an existing model, but at least trainset or testset is
            // required so the invocation has useful work to perform.
            if (!read_required_string(root, "config", result.configuration_file, error) ||
                !read_required_string(root, "model", result.model_file, error) ||
                !read_optional_string(root, "trainset", result.trainset_file, error) ||
                !read_optional_string(root, "testset", result.testset_file, error) ||
                !read_optional_string(root, "report", result.report_file, error)) return false;
            if (!result.trainset_file && !result.testset_file) {
                error = "offline configuration requires 'trainset' or 'testset'"; return false;
            }
            return true;
        }

        // Online has no model/config file paths: every dataset message carries
        // its own configuration, and every successful training is published.
        if (!root.contains("nats") || !root.at("nats").is_object() ||
            !root.contains("subjects") || !root.at("subjects").is_object() ||
            !root.contains("retry") || !root.at("retry").is_object()) {
            error = "online configuration requires 'nats', 'subjects', and 'retry' objects";
            return false;
        }
        const json& nats = root.at("nats");
        const json& subjects = root.at("subjects");
        const json& retry = root.at("retry");
        std::string address;
        std::uint64_t port = 0;
        if (!read_required_string(nats, "address", address, error) ||
            !read_uint64(nats, "port", port, error, true) ||
            !read_required_string(subjects, "dataset_host", result.dataset_subject, error) ||
            !read_required_string(subjects, "model_host", result.model_subject, error) ||
            !read_required_string(subjects, "shutdown", result.shutdown_subject, error) ||
            !read_uint64(retry, "delay_ms", result.retry_delay_ms, error) ||
            !read_uint64(retry, "attempts", result.retry_attempts, error, true)) return false;
        if (port > 65535) { error = "nats.port must be between 1 and 65535"; return false; }
        result.nats_url = "nats://" + address + ":" + std::to_string(port);
        return true;
    } catch (const std::exception& exception) {
        error = std::string("invalid runtime configuration: ") + exception.what(); return false;
    }
}

bool redirect_stderr(const std::string& path, std::string& error) {
    // Redirect both C stderr and the C++ streams that normally use it. The
    // file is opened in append mode so restarting the process preserves logs.
    // Probe first because freopen closes stderr before opening its replacement.
    std::FILE* probe = std::fopen(path.c_str(), "a");
    if (!probe) { error = "cannot open log file: " + path; return false; }
    std::fclose(probe);
    if (!std::freopen(path.c_str(), "a", stderr)) {
        error = "cannot redirect stderr to log file: " + path; return false;
    }
    std::setvbuf(stderr, nullptr, _IONBF, 0); return true;
}

bool is_default(const json& value) {
    // The learner's defaults remain in boost::learner. This helper only
    // recognizes the configuration spelling that means "leave it unchanged".
    return value.is_string() && value.get<std::string>() == "default";
}

bool integer_parameter(const json& value, int& result, const char* name,
                       std::string& error) {
    // Parse an integer hyperparameter and reject JSON floating-point values,
    // even when their mathematical value happens to be a whole number.
    if (!value.is_number_integer()) {
        error = std::string("hyperparameter '") + name + "' must be an integer";
        return false;
    }
    try { result = value.get<int>(); }
    catch (...) {
        error = std::string("hyperparameter '") + name + "' is outside int range";
        return false;
    }
    return true;
}

bool real_parameter(const json& value, float& result, const char* name,
                    std::string& error) {
    // Parse a numeric floating-point hyperparameter. The learner setter still
    // performs the semantic range check after this conversion.
    if (!value.is_number()) {
        error = std::string("hyperparameter '") + name + "' must be numeric";
        return false;
    }
    try { result = value.get<float>(); }
    catch (...) {
        error = std::string("hyperparameter '") + name + "' is not a valid float";
        return false;
    }
    return true;
}

// Applies only explicit numeric overrides. Leaving a field as "default"
// deliberately leaves the learner's own documented default untouched.
bool apply_hyperparameters(const hyperparameters& values,
                           boost::learner& learner, std::string& error) {
    // Apply the six validated runtime values to one learner instance. A
    // failed setter means the number has the wrong semantic range, such as
    // zero max_population or a negative growth_rate.
    // The learner owns the authoritative defaults. We call a setter only for
    // numeric overrides, so "default" cannot accidentally become a guessed
    // value maintained in this CLI.
    int integer_value = 0;
    float real_value = 0.0f;
    if (!is_default(values.max_features)) {
        if (!integer_parameter(values.max_features, integer_value, "max_features", error) ||
            !learner.set_max_features(integer_value)) {
            if (error.empty()) error = "invalid max_features"; return false;
        }
    }
    if (!is_default(values.min_samples_leaf)) {
        if (!integer_parameter(values.min_samples_leaf, integer_value, "min_samples_leaf", error) ||
            !learner.set_min_samples_leaf(integer_value)) {
            if (error.empty()) error = "invalid min_samples_leaf"; return false;
        }
    }
    if (!is_default(values.min_samples_split)) {
        if (!integer_parameter(values.min_samples_split, integer_value, "min_samples_split", error) ||
            !learner.set_min_samples_split(integer_value)) {
            if (error.empty()) error = "invalid min_samples_split"; return false;
        }
    }
    if (!is_default(values.growth_rate)) {
        if (!real_parameter(values.growth_rate, real_value, "growth_rate", error) ||
            !learner.set_growth_rate(real_value)) {
            if (error.empty()) error = "invalid growth_rate"; return false;
        }
    }
    if (!is_default(values.max_population)) {
        if (!integer_parameter(values.max_population, integer_value, "max_population", error) ||
            !learner.set_max_population(integer_value)) {
            if (error.empty()) error = "invalid max_population"; return false;
        }
    }
    if (!is_default(values.min_accuracy)) {
        if (!real_parameter(values.min_accuracy, real_value, "min_accuracy", error) ||
            !learner.set_min_accuracy(real_value)) {
            if (error.empty()) error = "invalid min_accuracy"; return false;
        }
    }
    return true;
}

std::unique_ptr<config> load_config_file(const std::string& path) {
    // Constructing config may print a detailed validation error itself. This
    // wrapper owns the object so it remains alive while datasets are loaded.
    // configuration's constructor reports detailed structural errors itself
    // and leaves an invalid object empty; this wrapper adds the file context.
    std::ifstream file(path);
    if (!file) { std::cerr << "cannot open configuration file: " << path << '\n'; return nullptr; }
    auto result = std::make_unique<config>(file);
    if (!*result) { std::cerr << "configuration file is invalid: " << path << '\n'; return nullptr; }
    return result;
}

std::unique_ptr<dataset> load_dataset_file(const std::string& path, const config& configuration) {
    // Dataset construction translates label strings into IDs using the exact
    // configuration supplied here.
    // Dataset labels are converted to compact IDs using this exact config, so
    // the configuration must outlive the returned dataset.
    std::ifstream file(path);
    if (!file) { std::cerr << "cannot open dataset file: " << path << '\n'; return nullptr; }
    auto result = std::make_unique<dataset>(file, configuration);
    if (!*result) { std::cerr << "dataset file is invalid: " << path << '\n'; return nullptr; }
    return result;
}

bool write_model_file(const std::string& path, const boost& model) {
    // Serialize only the boost model for offline use. The configuration is a
    // separate file in offline mode.
    // Offline files contain the binary boost only. The separate configuration
    // file remains the source of goal_id and the feature/label mapping.
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file || !model.write(file) || !file) {
        std::cerr << "failed to write model file: " << path << '\n'; return false;
    }
    return true;
}

bool read_model_file(const std::string& path, boost& model) {
    // boost::read performs magic/version/digest/endianness validation and
    // returns false for an incompatible or corrupted model.
    std::ifstream file(path, std::ios::binary);
    if (!file || !model.read(file)) {
        std::cerr << "model file is invalid or incompatible: " << path << '\n'; return false;
    }
    return true;
}

void update_test_report(json& report, const boost::eval* evaluation,
                        std::size_t size) {
    // The pointer is null when no testset was configured. JSON null makes
    // "not tested" distinguishable from an actual measured zero.
    // A null evaluation means no testset was supplied. JSON null deliberately
    // distinguishes "not tested" from a measured zero accuracy or zero size.
    if (!evaluation) {
        report["tests_accuracy"] = nullptr;
        report["tests_size"] = nullptr;
        report["tests_misclassified"] = nullptr;
    } else {
        report["tests_accuracy"] = evaluation->accuracy;
        report["tests_size"] = size;
        report["tests_misclassified"] = evaluation->misclassified.size();
    }
}

bool emit_report(const json& report, const std::optional<std::string>& path) {
    // Reports go to stdout by default. A configured report path receives the
    // same JSON instead, which keeps stdout available for other automation.
    if (!path) { std::cout << report.dump(2) << '\n'; return true; }
    std::ofstream file(*path, std::ios::trunc);
    if (!file) { std::cerr << "cannot open report file: " << *path << '\n'; return false; }
    file << report.dump(2) << '\n';
    return static_cast<bool>(file);
}

bool train_model(const dataset& samples, const config& configuration,
                 const hyperparameters& parameters, boost& model, json& report) {
    // Create, configure, and run one learner. The returned report is the
    // learner's per-stage training report; callers may add test information.
    // The learner stores references, so all arguments remain alive until the
    // returned model has been produced and evaluated by the caller.
    boost::learner learner(samples, configuration);
    std::string error;
    if (!apply_hyperparameters(parameters, learner, error)) {
        std::cerr << error << '\n'; return false;
    }
    model = learner.learn(report);
    if (report.value("population", 0) == 0) {
        std::cerr << "learner produced an empty model\n"; return false;
    }
    return true;
}

int run_offline(const runtime_config& settings) {
    // Offline workflow: load config, load available datasets, either train or
    // load a model, optionally evaluate, then emit one final JSON report.
    // Load both datasets before training. This catches a bad testset before a
    // new model is written, avoiding a successful-looking partial run.
    auto configuration = load_config_file(settings.configuration_file);
    if (!configuration) return 1;
    std::unique_ptr<dataset> trainset;
    if (settings.trainset_file) {
        trainset = load_dataset_file(*settings.trainset_file, *configuration);
        if (!trainset) return 1;
    }
    std::unique_ptr<dataset> testset;
    if (settings.testset_file) {
        testset = load_dataset_file(*settings.testset_file, *configuration);
        if (!testset) return 1;
    }
    boost model;
    json report;
    if (trainset) {
        std::clog << "training model from " << *settings.trainset_file << '\n';
        if (!train_model(*trainset, *configuration, settings.parameters, model, report)) return 1;
        if (!write_model_file(settings.model_file, model)) return 1;
    } else {
        std::clog << "no trainset supplied; loading model from " << settings.model_file << '\n';
        if (!read_model_file(settings.model_file, model)) return 1;
        report = json::object();
    }
    if (testset) {
        const boost::eval evaluation = model.evaluate(*testset, *configuration);
        update_test_report(report, &evaluation, testset->size());
        std::clog << "tested " << testset->size() << " samples; accuracy="
                  << evaluation.accuracy << ", misclassified="
                  << evaluation.misclassified.size() << '\n';
    } else update_test_report(report, nullptr, 0);
    return emit_report(report, settings.report_file) ? 0 : 1;
}

struct online_state {
    // This object is shared by the main training thread and NATS callback
    // threads. Every field below is accessed only while `mutex` is locked.
    std::mutex mutex;
    std::condition_variable wake;
    std::optional<std::string> pending_dataset;
    bool busy = false;
    bool shutdown = false;
    bool connection_closed = false;

    // NATS callbacks execute on library threads while the main thread trains.
    // The mutex protects the one-slot handoff. Only one idle dataset is
    // retained; while busy, every newly arriving dataset is explicitly
    // discarded as required by the online protocol.
    void post_dataset(std::string payload) {
        // A callback must stay quick: it copies the message and either stores
        // it in the one-slot mailbox or drops it. It never trains in a NATS
        // callback thread.
        std::lock_guard<std::mutex> lock(mutex);
        if (busy || pending_dataset) {
            std::clog << "discarded dataset received while learner was busy or already queued\n";
            return;
        }
        pending_dataset = std::move(payload);
        wake.notify_one();
    }
    void post_shutdown() {
        // Shutdown is sticky: once any shutdown message arrives, the main
        // loop will stop at its next event boundary.
        std::lock_guard<std::mutex> lock(mutex); shutdown = true; wake.notify_one();
    }
    void post_connection_closed() {
        // The closed callback prevents the main thread from waiting forever
        // after NATS has permanently lost the connection.
        std::lock_guard<std::mutex> lock(mutex); connection_closed = true; wake.notify_one();
    }
    enum class event { dataset, shutdown, connection_lost };
    std::pair<event, std::string> wait_for_work() {
        // The main thread sleeps here instead of polling. The predicate is
        // checked again after every wake-up to handle spurious wake-ups.
        std::unique_lock<std::mutex> lock(mutex);
        wake.wait(lock, [&] { return shutdown || connection_closed || pending_dataset.has_value(); });
        if (shutdown) return {event::shutdown, {}};
        if (connection_closed) return {event::connection_lost, {}};
        busy = true;
        std::string payload = std::move(*pending_dataset);
        pending_dataset.reset();
        return {event::dataset, std::move(payload)};
    }
    void finish_dataset() {
        // Called by the main thread after processing, including failure paths,
        // so callbacks may accept the next dataset.
        std::lock_guard<std::mutex> lock(mutex); busy = false;
    }
};

std::string copy_message(natsMsg* message) {
    // NATS owns the message object. Copy its bytes before destroying it.
    const char* data = natsMsg_GetData(message);
    const int length = natsMsg_GetDataLength(message);
    if (!data || length <= 0) return {};
    return std::string(data, static_cast<std::size_t>(length));
}

void on_dataset(natsConnection*, natsSubscription*, natsMsg* message, void* closure) {
    // This callback only transfers ownership of the payload to online_state.
    static_cast<online_state*>(closure)->post_dataset(copy_message(message));
    natsMsg_Destroy(message);
}
void on_shutdown(natsConnection*, natsSubscription*, natsMsg* message, void* closure) {
    // The shutdown payload is intentionally ignored: any message is enough.
    static_cast<online_state*>(closure)->post_shutdown();
    natsMsg_Destroy(message);
}
void on_connection_closed(natsConnection*, void* closure) {
    // NATS calls this when the connection is closed for good.
    static_cast<online_state*>(closure)->post_connection_closed();
}

struct nats_resources {
    // RAII owner for NATS resources. Destruction closes the connection and
    // destroys subscriptions on every exit path.
    natsConnection* connection = nullptr;
    natsSubscription* dataset = nullptr;
    natsSubscription* shutdown = nullptr;
    nats_resources() = default;
    nats_resources(const nats_resources&) = delete;
    nats_resources& operator=(const nats_resources&) = delete;
    ~nats_resources() {
        if (connection) natsConnection_Close(connection);
        natsSubscription_Destroy(dataset);
        natsSubscription_Destroy(shutdown);
        natsConnection_Destroy(connection);
    }
};

bool connect_online(const runtime_config& settings, online_state& state,
                   nats_resources& resources) {
    // Try the configured number of times. Each attempt creates a fresh
    // connection and both subscriptions; a failed attempt is fully cleaned
    // up before the configured delay.
    // A fresh options/connection/subscription set is attempted each time.
    // Failed resources are destroyed before sleeping, so retries do not leak
    // sockets or leave callbacks attached to an abandoned connection.
    for (std::uint64_t attempt = 1; attempt <= settings.retry_attempts; ++attempt) {
        natsOptions* options = nullptr;
        natsStatus status = natsOptions_Create(&options);
        if (status == NATS_OK) status = natsOptions_SetURL(options, settings.nats_url.c_str());
        if (status == NATS_OK) status = natsOptions_SetClosedCB(options, on_connection_closed, &state);
        if (status == NATS_OK) status = natsConnection_Connect(&resources.connection, options);
        natsOptions_Destroy(options);
        if (status == NATS_OK)
            status = natsConnection_Subscribe(&resources.dataset, resources.connection,
                                               settings.dataset_subject.c_str(), on_dataset, &state);
        if (status == NATS_OK)
            status = natsConnection_Subscribe(&resources.shutdown, resources.connection,
                                               settings.shutdown_subject.c_str(), on_shutdown, &state);
        if (status == NATS_OK) {
            std::clog << "connected to NATS on attempt " << attempt << '\n'; return true;
        }
        std::cerr << "NATS attempt " << attempt << " failed: " << natsStatus_GetText(status) << '\n';
        if (resources.connection) {
            natsConnection_Close(resources.connection);
            natsConnection_Destroy(resources.connection);
            resources.connection = nullptr;
        }
        natsSubscription_Destroy(resources.dataset);
        natsSubscription_Destroy(resources.shutdown);
        resources.dataset = nullptr;
        resources.shutdown = nullptr;
        if (attempt < settings.retry_attempts)
            std::this_thread::sleep_for(std::chrono::milliseconds(settings.retry_delay_ms));
    }
    return false;
}

bool load_online_dataset(const std::string& payload,
                         std::unique_ptr<config>& configuration,
                         std::unique_ptr<dataset>& samples,
                         json& configuration_json) {
    // Online input is two adjacent documents. First parse the JSON config
    // prefix, then let dataset consume the remaining JSON array from the same
    // binary-capable stream.
    try {
        std::istringstream stream(payload, std::ios::in | std::ios::binary);
        stream >> configuration_json;
        if (stream.fail() || !configuration_json.is_object()) {
            std::cerr << "received dataset has an invalid configuration JSON prefix\n";
            return false;
        }
        // The config is built from a copy of the JSON prefix while dataset
        // reads the original stream from the first byte after that prefix.
        // This preserves the concatenated wire format without requiring the
        // configuration class to retain the original key strings.
        std::istringstream config_stream(configuration_json.dump());
        configuration = std::make_unique<config>(config_stream);
        if (!*configuration) return false;
        samples = std::make_unique<dataset>(stream, *configuration);
        return static_cast<bool>(*samples);
    } catch (const std::exception& exception) {
        std::cerr << "received dataset could not be loaded: " << exception.what() << '\n';
        return false;
    }
}

int run_online(const runtime_config& settings) {
    // Only this function trains and publishes. Callback threads merely fill
    // online_state, which gives the busy/drop rule one clear owner.
    // The main thread is the only thread allowed to train or publish. NATS
    // callbacks only copy messages into online_state and wake this loop.
    online_state state;
    nats_resources resources;
    if (!connect_online(settings, state, resources)) {
        std::cerr << "unable to connect to NATS after configured attempts\n"; return 1;
    }
    for (;;) {
        auto [kind, payload] = state.wait_for_work();
        if (kind == online_state::event::shutdown) return 0;
        if (kind == online_state::event::connection_lost) {
            std::cerr << "NATS connection was closed\n"; return 1;
        }
        struct guard { online_state& state; ~guard() { state.finish_dataset(); } } busy_guard{state};

        std::unique_ptr<config> configuration;
        std::unique_ptr<dataset> samples;
        json configuration_json;
        if (!load_online_dataset(payload, configuration, samples, configuration_json)) continue;

        boost model;
        json report;
        if (!train_model(*samples, *configuration, settings.parameters, model, report)) {
            std::cerr << "received dataset could not be trained\n"; continue;
        }
        std::ostringstream model_stream(std::ios::out | std::ios::binary);
        if (!model.write(model_stream)) {
            std::cerr << "trained model could not be serialized\n"; continue;
        }
        const std::string message = configuration_json.dump() + model_stream.str();
        natsStatus status = natsConnection_Publish(resources.connection,
                                                    settings.model_subject.c_str(),
                                                    message.data(), static_cast<int>(message.size()));
        if (status == NATS_OK) status = natsConnection_Flush(resources.connection);
        if (status != NATS_OK) {
            std::cerr << "failed to publish trained model: " << natsStatus_GetText(status) << '\n';
            return 1;
        }
        std::clog << "trained and published model for " << samples->size()
                  << " samples; report=" << report.dump() << '\n';
    }
}

} // namespace

int main(int argc, char* argv[]) {
    // The CLI intentionally requires exactly one runtime configuration path.
    // All deployment choices belong in that file, not in compiled defaults.
    if (argc != 2) {
        std::cerr << "usage: PhantomX-learner <runtime-config.json>\n"; return 2;
    }
    // Store the parsed, validated runtime settings in a typed structure.
    runtime_config settings;
    // `error` receives a human-readable validation or file-opening message.
    std::string error;
    // Do not open model/dataset files or connect to NATS until validation is complete.
    if (!read_runtime_config(argv[1], settings, error)) {
        std::cerr << error << '\n'; return 1;
    }
    // Redirect only after parsing, because the log filename comes from JSON.
    if (settings.log_file) {
        std::string log_error;
        if (!redirect_stderr(*settings.log_file, log_error))
            std::cerr << "warning: " << log_error << "; continuing with stderr\n";
    }
    // Dispatch to exactly one mode selected by the validated `mode` field.
    return settings.selected_mode == mode::offline
        ? run_offline(settings) : run_online(settings);
}
