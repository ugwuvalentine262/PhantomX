// ============================================================================
//  PhantomX-thinker
// ============================================================================
//
//  This executable is a NATS prediction service. It receives a serialized
//  model and configuration, then converts binary feature-index samples into
//  binary prediction messages.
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
//          "output": "phantomx.predictions"
//        }
//      }
//
//  All five values are required. The address and port form the NATS URL
//  `nats://address:port`; subjects are used exactly as supplied.
//
//  Model messages have this exact layout:
//
//      [JSON configuration][serialized boost model]
//
//  Configuration parsing consumes only the first JSON document, leaving the
//  stream positioned at the first byte of the serialized boost model.
//
//  Input messages contain:
//
//      uint64_t count
//      int32_t  indexes[count]
//
//  Output messages contain:
//
//      uint64_t count
//      repeated count times: uint64_t label.args[8], double weight
//
//  Predictions are sorted by descending weight. Equal-weight predictions use
//  the deterministic label ordering as their tie-breaker.
//
//  Startup and processing sequence:
//
//    1. Parse the runtime JSON file.
//    2. Connect to NATS and create model/input subscriptions.
//    3. Wait for and load one model message.
//    4. Receive input samples, predict, serialize, and publish forever.
//    5. Clean up NATS objects when a receive or publish operation fails.
//
// ============================================================================

#include <nats/nats.h>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include <boost.hpp>
#include <configuration.hpp>

#include "boost.hpp"

namespace {

using json = nlohmann::json;
using PhantomX::boost;
using PhantomX::config;
using PhantomX::indexes;

struct runtime_config {
    std::string url;
    std::string input_subject;
    std::string model_subject;
    std::string output_subject;
};

// Reads and validates the executable's required runtime JSON file. This does
// not connect to NATS; separating validation from networking makes startup
// errors easier to understand.
bool read_runtime_config(const std::string& path,
                         runtime_config& result,
                         std::string& error) {
    std::ifstream file(path);
    if (!file) {
        error = "cannot open runtime configuration file: " + path;
        return false;
    }

    try {
        const json root = json::parse(file);
        if (!root.is_object() || !root.contains("nats") ||
            !root.contains("subjects") || !root.at("nats").is_object() ||
            !root.at("subjects").is_object()) {
            error = "runtime configuration must contain object members 'nats' and 'subjects'";
            return false;
        }

        const json& nats = root.at("nats");
        const json& subjects = root.at("subjects");
        if (!nats.contains("address") || !nats.at("address").is_string() ||
            !nats.contains("port") || !nats.at("port").is_number_integer() ||
            !subjects.contains("input") || !subjects.at("input").is_string() ||
            !subjects.contains("model") || !subjects.at("model").is_string() ||
            !subjects.contains("output") || !subjects.at("output").is_string()) {
            error = "runtime configuration requires nats.address, nats.port, "
                    "subjects.input, subjects.model, and subjects.output";
            return false;
        }

        const auto port = nats.at("port").get<std::int64_t>();
        if (port < 1 || port > 65535) {
            error = "nats.port must be between 1 and 65535";
            return false;
        }

        const std::string address = nats.at("address").get<std::string>();
        if (address.empty()) {
            error = "nats.address must not be empty";
            return false;
        }

        result.url = "nats://" + address + ":" + std::to_string(port);
        result.input_subject = subjects.at("input").get<std::string>();
        result.model_subject = subjects.at("model").get<std::string>();
        result.output_subject = subjects.at("output").get<std::string>();
        if (result.input_subject.empty() || result.model_subject.empty() ||
            result.output_subject.empty()) {
            error = "NATS subjects must not be empty";
            return false;
        }
        return true;
    } catch (const std::exception& exception) {
        error = std::string("invalid runtime configuration: ") + exception.what();
        return false;
    }
}

// Reads one trivially-copyable value from a binary stream.
template <typename T>
bool read_binary(std::istream& stream, T& value) {
    stream.read(reinterpret_cast<char*>(&value), sizeof(value));
    return static_cast<bool>(stream);
}

// Appends one trivially-copyable value to an outgoing binary payload.
template <typename T>
void append_binary(std::string& output, const T& value) {
    output.append(reinterpret_cast<const char*>(&value), sizeof(value));
}

// Decodes one NATS input payload into the sorted feature-index vector expected
// by boost::thinker. The declared count is checked and trailing bytes are
// rejected so malformed messages cannot be silently accepted.
bool decode_input(const void* data, int length, indexes& sample) {
    if (data == nullptr || length < 0) return false;

    std::string payload(static_cast<const char*>(data),
                        static_cast<std::size_t>(length));
    std::istringstream stream(payload, std::ios::in | std::ios::binary);
    // The first field declares how many int32 indexes follow.
    std::uint64_t count = 0;
    if (!read_binary(stream, count) || count > 10'000'000) return false;

    sample.clear();
    sample.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t i = 0; i < count; ++i) {
        std::int32_t value = 0;
        if (!read_binary(stream, value) || value < 0) return false;
        sample.push_back(static_cast<int>(value));
    }
    // A valid payload must contain exactly the declared vector.
    return stream.peek() == std::char_traits<char>::eof();
}

// Loads the concatenated [JSON configuration][boost model] payload. The
// configuration cannot be default-constructed, so it is returned through a
// unique_ptr. The pointer remains alive while the thinker uses the model.
bool load_model(const void* data, int length,
                std::unique_ptr<config>& configuration,
                boost& model) {
    if (data == nullptr || length < 0) return false;

    std::string payload(static_cast<const char*>(data),
                        static_cast<std::size_t>(length));
    std::istringstream stream(payload, std::ios::in | std::ios::binary);
    // The configuration parser consumes only the JSON prefix; boost::read()
    // then consumes the remaining serialized model bytes.
    auto loaded_configuration = std::make_unique<config>(stream);
    if (!*loaded_configuration || !model.read(stream)) return false;

    configuration = std::move(loaded_configuration);
    return true;
}

// Copies the result map into a vector, sorts it by descending score, and
// serializes the sorted labels and weights into the output wire format.
std::string encode_predictions(
    const PhantomX::decision_tree::thinker::result& result) {
    using prediction = std::pair<PhantomX::decision_tree::thinker::label, double>;
    std::vector<prediction> predictions;
    predictions.reserve(result.predictions().size());
    for (const auto& entry : result.predictions()) predictions.push_back(entry);

    std::sort(predictions.begin(), predictions.end(),
              [](const prediction& left, const prediction& right) {
                  if (left.second != right.second) {
                      return left.second > right.second;
                  }
                  return left.first < right.first;
              });

    std::string output;
    append_binary(output, static_cast<std::uint64_t>(predictions.size()));
    for (const auto& [label, weight] : predictions) {
        for (std::uint64_t argument : label.args) append_binary(output, argument);
        append_binary(output, weight);
    }
    return output;
}

void destroy_message(natsMsg*& message) {
    if (message != nullptr) natsMsg_Destroy(message);
    message = nullptr;
}

} // namespace

int main(int argc, char* argv[]) {
    // Deployment-specific addresses and subjects must come from the supplied
    // JSON file. Refuse both missing and extra command-line arguments.
    if (argc != 2) {
        std::cerr << "usage: PhantomX-thinker <runtime-config.json>\n";
        return 2;
    }

    runtime_config settings;
    std::string error;
    if (!read_runtime_config(argv[1], settings, error)) {
        std::cerr << error << '\n';
        return 1;
    }

    // Connect only after the complete runtime configuration has been checked.
    natsConnection* connection = nullptr;
    natsStatus status = natsConnection_ConnectTo(&connection, settings.url.c_str());
    if (status != NATS_OK) {
        std::cerr << "NATS connection failed: " << natsStatus_GetText(status) << '\n';
        return 1;
    }

    natsSubscription* model_subscription = nullptr;
    natsSubscription* input_subscription = nullptr;
    status = natsConnection_SubscribeSync(
        &model_subscription, connection, settings.model_subject.c_str());
    if (status != NATS_OK) {
        std::cerr << "model subscription failed: " << natsStatus_GetText(status) << '\n';
        natsConnection_Destroy(connection);
        return 1;
    }
    status = natsConnection_SubscribeSync(
        &input_subscription, connection, settings.input_subject.c_str());
    if (status != NATS_OK) {
        std::cerr << "input subscription failed: " << natsStatus_GetText(status) << '\n';
        natsSubscription_Destroy(model_subscription);
        natsConnection_Destroy(connection);
        return 1;
    }

    // A model must arrive before input samples can be interpreted. Both
    // subscriptions are created first, so early input messages may remain
    // queued by NATS while the model is loading.
    natsMsg* model_message = nullptr;
    status = natsSubscription_NextMsg(&model_message, model_subscription, -1);
    if (status != NATS_OK) {
        std::cerr << "failed to receive model: " << natsStatus_GetText(status) << '\n';
        natsSubscription_Destroy(input_subscription);
        natsSubscription_Destroy(model_subscription);
        natsConnection_Destroy(connection);
        return 1;
    }

    std::unique_ptr<config> configuration;
    boost model;
    const bool model_loaded = load_model(
        natsMsg_GetData(model_message), natsMsg_GetDataLength(model_message),
        configuration, model);
    destroy_message(model_message);
    if (!model_loaded) {
        std::cerr << "received model could not be loaded\n";
        natsSubscription_Destroy(input_subscription);
        natsSubscription_Destroy(model_subscription);
        natsConnection_Destroy(connection);
        return 1;
    }

    // The thinker stores non-owning references. Keep both objects alive for
    // the complete processing loop.
    PhantomX::boost::thinker predictor(model, *configuration);
    for (;;) {
        natsMsg* input_message = nullptr;
        status = natsSubscription_NextMsg(&input_message, input_subscription, -1);
        if (status != NATS_OK) {
            std::cerr << "failed to receive input: " << natsStatus_GetText(status) << '\n';
            break;
        }

        indexes sample;
        // Reject malformed input without invoking the predictor or publishing
        // a partial result.
        if (decode_input(natsMsg_GetData(input_message),
                         natsMsg_GetDataLength(input_message), sample)) {
            const auto predictions = predictor.predict(sample);
            const std::string payload = encode_predictions(predictions);
            // Keep payload alive through Publish and Flush because this is
            // the complete message body sent to NATS.
            status = natsConnection_Publish(
                connection, settings.output_subject.c_str(), payload.data(),
                static_cast<int>(payload.size()));
            if (status == NATS_OK) status = natsConnection_Flush(connection);
        } else {
            status = NATS_ERR;
            std::cerr << "discarded malformed input sample\n";
        }

        destroy_message(input_message);
        if (status != NATS_OK) {
            std::cerr << "failed to publish prediction: " << natsStatus_GetText(status) << '\n';
            break;
        }
    }

    natsSubscription_Destroy(input_subscription);
    natsSubscription_Destroy(model_subscription);
    natsConnection_Destroy(connection);
    return 1;
}
