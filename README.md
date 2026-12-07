# PhantomX

PhantomX is a C++ machine-learning application built around configurable
datasets, decision-tree models, and boosted model ensembles. It provides two
command-line programs:

- `phantomx-learner` trains and evaluates models.
- `phantomx-thinker` loads models and serves predictions through NATS.

The project uses C++20. JSON is used for configuration and datasets, while
trained models are stored in a validated binary format.

## Requirements

You need:

- CMake 3.20 or newer
- A C++20 compiler
- Optionally Ninja or another CMake generator (select it with
  `make CMAKE_GENERATOR=Ninja`; otherwise CMake picks the platform default)
- A NATS C installation that exports the static CMake target
  `cnats::nats_static`
- OpenSSL development libraries

The NATS installation must provide `nats/nats.h`, `libnats_static.a` (or the
platform equivalent), and its CMake package file. The build expects the NATS
package to be discoverable through `CMAKE_PREFIX_PATH`.

## Building

The simplest build uses the provided Makefile:

```sh
make
```

The Makefile uses normal CMake package discovery by default. If NATS or
OpenSSL is installed in a non-standard location, override the paths:

```sh
make NATS_ROOT=/path/to/nats OPENSSL_ROOT_DIR=/path/to/openssl CMAKE_PREFIX_PATH=/path/to/nats
```

The equivalent direct CMake commands are:

```sh
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH=/path/to/nats \
  -DNATS_ROOT=/path/to/nats \
  -DOPENSSL_ROOT_DIR=/path/to/openssl \
  -DOPENSSL_USE_STATIC_LIBS=TRUE

cmake --build build --parallel
```

The binaries are written to:

```text
build/bin/phantomx-learner.exe
build/bin/phantomx-thinker.exe
```

On non-Windows systems, the executable names do not include `.exe`.

To delete the build directory and start from a clean configure:

```sh
make clean
```

## Project layout

```text
CMakeLists.txt   root project (PhantomX): shared settings and dependencies
Makefile         one-command build wrapper
samples/         example schema, samples and runtime configurations
src/
  core/          static library phantomx-core (the inbuilt library)
    include/       public headers of the library
  tools/
    common/        headers shared by both programs (chunk_transfer.hpp)
    learner/       phantomx-learner (project PhantomXLearner)
    thinker/       phantomx-thinker (project PhantomXThinker)
```

The core library contains the dataset, decision-tree, and boosting code for
both the learning and the prediction side. `phantomx-learner` and
`phantomx-thinker` are thin command-line front ends that link it, together
with NATS and OpenSSL.

### Versions

The root project and each program have their own, independent
`MAJOR.MINOR.PATCH` version, declared in the `project()` command of the
matching `CMakeLists.txt`. The core library has no version of its own.

| Component | Declared in | Compile definitions |
| --- | --- | --- |
| PhantomX (root) | `CMakeLists.txt` | none |
| `phantomx-learner` | `src/tools/learner/CMakeLists.txt` | `PHANTOMX_LEARNER_VERSION_MAJOR`, `_MINOR`, `_PATCH` |
| `phantomx-thinker` | `src/tools/thinker/CMakeLists.txt` | `PHANTOMX_THINKER_VERSION_MAJOR`, `_MINOR`, `_PATCH` |

The compile definitions are plain integers available to the program's C++
code.

## Sample files

The [`samples`](samples) directory contains working starting points:

- [`schema.json`](samples/schema.json): feature groups, label
  groups, target arguments, and `goal_id`.
- [`samples.json`](samples/samples.json): sample training/testing data.
- [`learner-offline.json`](samples/learner-offline.json): offline learner
  runtime configuration.
- [`learner-online.json`](samples/learner-online.json): online learner runtime
  configuration.
- [`thinker.json`](samples/thinker.json): thinker runtime configuration.

The paths in the sample learner configuration files are written for execution
from the project root.

## Running the learner

The learner requires exactly one runtime configuration file.

### Offline mode

Offline mode reads the dataset schema and samples from files. With the
provided sample configuration:

```sh
./build/bin/phantomx-learner samples/learner-offline.json
```

When a `trainset` is configured, the learner trains a model and writes it to
the configured `model` path. When a `testset` is configured, it evaluates the
model. Reports always contain exactly two top-level fields, `training` and
`testing`:

```json
{
  "training": {
    "dataset_size": 6,
    "hyperparameter": {
      "max_features": -1,
      "min_samples_leaf": -1,
      "min_samples_split": -1,
      "growth_rate": 2.5,
      "max_population": 20,
      "min_accuracy": 0.5
    },
    "population": 1,
    "metrics": [
      {
        "accuracy": 0.0,
        "misclassified": 6
      }
    ],
    "decision_tree_reports": []
  },
  "testing": {
    "dataset_size": 6,
    "accuracy": 0.0,
    "misclassified_samples": 6
  }
}
```

The `training` field is `null` for test-only runs, and the fields inside
`testing` are `null` when no testset is configured. The report is written to
the configured report path or printed to standard output.

### Online mode

Online mode connects to NATS, subscribes to the configured dataset and
shutdown subjects, and publishes trained models to the model subject:

```sh
./build/bin/phantomx-learner samples/learner-online.json
```

Dataset payloads contain:

```text
[schema JSON][samples JSON]
```

Published model payloads contain:

```text
[schema JSON][serialized boost model]
```

Both travel as chunked transfers (see [Large payloads](#large-payloads-chunked-transfers)),
and the online configuration must contain a `limits` object (see
[Learner online limits](#learner-online-limits)).

The learner processes one dataset at a time. A dataset counts as received once
all of its chunks have arrived; datasets received while the learner is busy are
discarded. A message on the configured shutdown subject stops the learner
successfully.

## Running the thinker

The thinker is the prediction service. It requires a runtime configuration:

```sh
./build/bin/phantomx-thinker samples/thinker.json
```

It subscribes to the configured model, input, and shutdown subjects. Models
published by the online learner can be sent to the thinker's model subject.
Input payloads contain feature indexes, and prediction results are published
to the configured output subject. Model, input, and output payloads travel as
chunked transfers (see [Large payloads](#large-payloads-chunked-transfers)), and
the thinker's runtime configuration must contain a `retry` object (see
[Connection retry](#connection-retry)) and a `limits` object (see
[Thinker limits](#thinker-limits)).

The thinker can also load an initial model file by setting the optional
`model` field in its runtime configuration. A shutdown message on the
configured shutdown subject stops it successfully.

## Configuration notes

The learner and thinker runtime configurations are separate from the data
configuration. The dataset schema must contain:

```json
{
  "goal_id": 0,
  "x": {"feature_group": [0]},
  "y": {"label_group": [0]},
  "args": [["label_group"]]
}
```

## Large payloads (chunked transfers)

A NATS server refuses any single message larger than its `max_payload` setting
(1 MB unless the server was configured otherwise), and datasets, models, and
prediction lists are often larger. PhantomX therefore sends these payloads as
numbered chunks and reassembles them on the receiving side:

| Program | Chunked subjects |
| --- | --- |
| `phantomx-learner` (online) | receives datasets, publishes models |
| `phantomx-thinker` | receives models and inputs, publishes outputs |

Every chunk is one NATS message made of a 32-byte header (transfer id, total
payload size, the marker `PXCH`, chunk index, chunk count, and a CRC-32 of the
whole payload) followed by a slice of the payload. The sender and the receiver
live in [`chunk_transfer.hpp`](src/tools/common/chunk_transfer.hpp) (`PhantomX::Chunks::publish`
and `PhantomX::Chunks::receiver`); the top of that file documents the exact
layout.

- Any program that publishes datasets or inputs, or reads outputs, must use the
  same chunk framing, even for a tiny payload (a transfer of one chunk).
- The shutdown subjects are not chunked; any message on them stops the program.
- Each chunked subject is assumed to have exactly one publisher.
- An incomplete, out-of-order, or corrupted transfer is logged and dropped as a
  whole. Plain NATS never redelivers, so the sender must send it again.

## Runtime configuration reference

Neither program has hidden defaults: every setting described below must be
written in the runtime JSON. Where a setting accepts the string `"default"`,
writing it explicitly selects the built-in value listed in the tables. Leaving
the key out is an error, not a request for the default.

### Learner hyperparameters

The learner requires a `hyperparameters` object holding all six keys whenever
it will train a model: always in online mode, and in offline mode when
`trainset` is supplied. Offline test-only runs may omit the object. Each value
is either a number or the string `"default"`. With `"default"`
the learner does not touch that setting and keeps the value built into
`boost::learner`.

| Key | Type | Default | What it controls |
| --- | --- | --- | --- |
| `max_features` | whole number | `-1` (no limit) | Number of features considered when evaluating the quality of each split. A negative value means every feature is considered at every split. |
| `min_samples_leaf` | whole number | `-1` (disabled) | Minimum number of samples required at any leaf node. A negative value ignores the constraint. |
| `min_samples_split` | whole number | `-1` (disabled) | Minimum number of samples a node needs before it may be split. A negative value ignores the constraint. |
| `growth_rate` | number | `2.5` | The constant `k` in `f(x) = e^(k * x) - 1`, which weights leaf nodes by purity. Must be greater than 0. This is not a boosting shrinkage or learning rate. |
| `max_population` | whole number | `20` | Maximum number of boosting stages, i.e. the upper bound on the number of trees in the ensemble. Must be greater than 0. |
| `min_accuracy` | number | `0.5` | Minimum accuracy as a fraction in the range (0, 1]. |

Example that keeps every built-in value:

```json
"hyperparameters": {
  "max_features": "default",
  "min_samples_leaf": "default",
  "min_samples_split": "default",
  "growth_rate": "default",
  "max_population": "default",
  "min_accuracy": "default"
}
```

Validation happens in two steps:

1. When the program starts, each number is checked for its type. Whole-number
   settings must be real whole numbers (`3`, not `3.0`) that fit in a C++
   `int`; the other settings must be finite numbers that fit in a `float`.
2. When training starts, the learner's own setters check that the value makes
   sense. `max_features`, `min_samples_leaf`, and `min_samples_split` accept
   any non-zero whole number (zero is rejected, negative values disable the
   constraint); `growth_rate` and `max_population` must be greater than 0; and
   `min_accuracy` must be greater than 0 and at most 1. In offline mode a
   rejected value ends the run with exit status 1. In online mode the dataset is
   dropped, the reason is logged, and the learner keeps serving.

### Learner online limits

The online learner configuration requires a `limits` object holding all three
keys below. Offline mode does not use it. Each value is a whole number of bytes
(1 or more) or the string `"default"`.

| Key | Default | Maximum | What it controls |
| --- | --- | --- | --- |
| `max_dataset_bytes` | `1073741824` (1 GiB) | 64-bit integer | Largest dataset payload accepted. A transfer announcing more is refused, which also protects against corrupt chunk headers. |
| `max_model_bytes` | `1073741824` (1 GiB) | 64-bit integer | Largest trained model published. A bigger model is logged and dropped instead of being sent. Keep it equal to the thinker's `max_model_bytes`, because the thinker refuses anything above its own limit. |
| `dataset_pending_bytes` | `1073741824` (1 GiB) | `2147483647` | How many bytes NATS may queue for the dataset subscription while the learner is still busy with earlier chunks. When the queue is full, NATS drops new messages ("slow consumer") and the transfer is ruined. |

Example:

```json
"limits": {
  "max_dataset_bytes": "default",
  "max_model_bytes": "default",
  "dataset_pending_bytes": 536870912
}
```

### Thinker limits

The thinker runtime configuration requires a `limits` object holding all four
keys below, each a whole number of bytes (1 or more) or the string `"default"`.

| Key | Default | Maximum | What it controls |
| --- | --- | --- | --- |
| `max_model_bytes` | `1073741824` (1 GiB) | 64-bit integer | Largest model payload accepted. A transfer announcing more is refused. |
| `max_input_bytes` | `67108864` (64 MiB) | 64-bit integer | Largest input payload accepted. |
| `model_pending_bytes` | `1073741824` (1 GiB) | `2147483647` | NATS queue limit for the model subscription (see `dataset_pending_bytes` above). |
| `input_pending_bytes` | `134217728` (128 MiB) | `2147483647` | NATS queue limit for the input subscription. |

Example:

```json
"limits": {
  "max_model_bytes": "default",
  "max_input_bytes": 67108864,
  "model_pending_bytes": "default",
  "input_pending_bytes": "default"
}
```

### Connection retry

Both the thinker and the online learner require a `retry` object holding both
keys below. They control how the program tries to reach the NATS server at
startup.

| Key | Accepted values | What it controls |
| --- | --- | --- |
| `delay_ms` | whole number of milliseconds, `0` or more | Pause after a failed attempt. A delay above one hour is capped at one hour and a warning is logged. |
| `attempts` | whole number, `1` or more | Total number of attempts; the first try counts as attempt 1. |

Example:

```json
"retry": {"delay_ms": 1000, "attempts": 5}
```

If every attempt fails, the program exits with status 1. For the thinker an
attempt also fails when one of its subscriptions cannot be created, and a failed
attempt is cleaned up before the pause. Once connected, neither program
reconnects on its own: losing an established connection for good ends the
program with status 1. A missing key, `null`, a negative or fractional number,
or `0` attempts stops the program at startup with a message naming the key.

### Notes on the limits

- `"default"` means the built-in value of the PhantomX program, not the default
  of the NATS library.
- The pending limits only bound the backlog waiting for the program to process
  chunks, not the total transfer size. Keep them comfortably above the burst
  the sender can produce before the receiver catches up. A higher limit can use
  more memory, because the queue only fills when the receiver falls behind.
- A missing key, `null`, `0`, a negative or fractional number, a number above
  the maximum, or any string other than `"default"` stops the program at
  startup with exit status 1 and a message naming the key.
