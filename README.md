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
- Ninja, if using the provided Makefile defaults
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

## Sample files

The [`samples`](samples) directory contains working starting points:

- [`configuration.json`](samples/configuration.json): feature groups, label
  groups, target arguments, and `goal_id`.
- [`dataset.json`](samples/dataset.json): sample training/testing data.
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

Offline mode reads the data configuration and datasets from files. With the
provided sample configuration:

```sh
./build/bin/phantomx-learner samples/learner-offline.json
```

When a `trainset` is configured, the learner trains a model and writes it to
the configured `model` path. When a `testset` is configured, it evaluates the
model and adds test accuracy, test size, and misclassification count to the
report. The report is written to the configured report path or printed to
standard output.

### Online mode

Online mode connects to NATS, subscribes to the configured dataset and
shutdown subjects, and publishes trained models to the model subject:

```sh
./build/bin/phantomx-learner samples/learner-online.json
```

Dataset messages contain:

```text
[configuration JSON][dataset JSON]
```

Published model messages contain:

```text
[configuration JSON][serialized boost model]
```

The learner processes one dataset at a time. Datasets received while it is
busy are discarded. A message on the configured shutdown subject stops the
learner successfully.

## Running the thinker

The thinker is the prediction service. It requires a runtime configuration:

```sh
./build/bin/phantomx-thinker samples/thinker.json
```

It subscribes to the configured model, input, and shutdown subjects. Models
published by the online learner can be sent to the thinker's model subject.
Input messages contain feature indexes, and prediction results are published
to the configured output subject.

The thinker can also load an initial model file by setting the optional
`model` field in its runtime configuration. A shutdown message on the
configured shutdown subject stops it successfully.

## Configuration notes

The learner and thinker runtime configurations are separate from the data
configuration. The data configuration must contain:

```json
{
  "goal_id": 0,
  "x": {"feature_group": [0]},
  "y": {"label_group": [0]},
  "args": [["label_group"]]
}
```

Learner hyperparameters must be explicitly present in the runtime JSON. Each
one may either be a numeric override or the string `"default"`, which keeps the
default defined by the learner implementation.
