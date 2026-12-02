
#include "OPUtils.hpp"
#include "OPSmartHostObject.hpp"
#include "OPTypes.hpp"
#ifndef OP_SQLITE_USE_LIBSQL
#include "OPBridge.hpp"
#endif
#include "OPMacros.hpp"
#include "OPWorkerThread.hpp"
#include <cstdio>
#include <fstream>
#include <limits>
#include <sys/stat.h>
#include <utility>

namespace opsqlite {

namespace jsi = facebook::jsi;
namespace react = facebook::react;

jsi::Value to_jsi(jsi::Runtime &rt, const JSVariant &value) {
  if (std::holds_alternative<bool>(value)) {
    return std::get<bool>(value);
  } else if (std::holds_alternative<int>(value)) {
    return jsi::Value(std::get<int>(value));
  } else if (std::holds_alternative<long long>(value)) {
    return jsi::Value(static_cast<double>(std::get<long long>(value)));
  } else if (std::holds_alternative<double>(value)) {
    return jsi::Value(std::get<double>(value));
  } else if (std::holds_alternative<std::string>(value)) {
    auto str = std::get<std::string>(value);
    return jsi::String::createFromUtf8(rt, str);
  } else if (std::holds_alternative<ArrayBuffer>(value)) {
    auto jsBuffer = std::get<ArrayBuffer>(value);
    jsi::Function array_buffer_ctor =
        rt.global().getPropertyAsFunction(rt, "ArrayBuffer");
    jsi::Object o = array_buffer_ctor.callAsConstructor(rt, (int)jsBuffer.size)
                        .getObject(rt);
    jsi::ArrayBuffer buf = o.getArrayBuffer(rt);
    memcpy(buf.data(rt), jsBuffer.data.get(), jsBuffer.size);
    return o;
  }

  return jsi::Value::null();

  // I wanted to use the visitor pattern here but on the ArrayBuffer case it
  // is somehow throwing a pointer exception Somehow the v.size or
  // v.data.get() is loosing the data when called from the lambda I'm guessing
  // the I created the shared pointer wrong and the memory is being freed
  // before the lambda is called
  //  return std::visit(
  //      [&](auto &&v) -> jsi::Value {
  //        using T = std::decay_t<decltype(v)>;
  //        if constexpr (std::is_same_v<T, bool>) {
  //          return jsi::Value(v);
  //        } else if constexpr (std::is_same_v<T, int>) {
  //          return jsi::Value(v);
  //        } else if constexpr (std::is_same_v<T, long long>) {
  //          return jsi::Value(
  //              static_cast<double>(v)); // JSI doesn't support long long
  //        } else if constexpr (std::is_same_v<T, double>) {
  //          return jsi::Value(v);
  //        } else if constexpr (std::is_same_v<T, std::string>) {
  //          return jsi::String::createFromUtf8(rt, v);
  //        } else if constexpr (std::is_same_v<T, ArrayBuffer>) {
  //          static jsi::Function buffer_constructor =
  //              rt.global().getPropertyAsFunction(rt, "ArrayBuffer");
  //          jsi::Object o =
  //              buffer_constructor.callAsConstructor(rt,
  //              static_cast<int>(v.size))
  //                  .getObject(rt);
  //          jsi::ArrayBuffer buf = o.getArrayBuffer(rt);
  //          memcpy(buf.data(rt), v.data.get(), v.size);
  //          return o;
  //        } else {
  //          return jsi::Value::null();
  //        }
  //      },
  //      value);
}

JSVariant to_variant(jsi::Runtime &rt, const jsi::Value &value) {
  if (value.isNull() || value.isUndefined()) {
    return JSVariant(nullptr);
  } else if (value.isBool()) {
    return JSVariant(value.getBool());
  } else if (value.isNumber()) {
    // Binding only ever emits sqlite3_bind_int (below) or sqlite3_bind_double
    // (see opsqlite_bind_statement) — the long long alternative always fell
    // through to sqlite3_bind_double anyway, so it added a redundant cast
    // and comparison here for no behavioral difference.
    double doubleVal = value.asNumber();
    // Casting a double outside int's range (or NaN) to int is undefined
    // behavior, so check the range first. Apple clang relies on it for x86_64
    // and binds every whole number from 2^31 up as INT_MIN.
    if (doubleVal >= std::numeric_limits<int>::min() &&
        doubleVal <= std::numeric_limits<int>::max()) {
      int intVal = static_cast<int>(doubleVal);
      if (intVal == doubleVal) {
        return JSVariant(intVal);
      }
    }
    return JSVariant(doubleVal);
  } else if (value.isString()) {
    std::string strVal = value.asString(rt).utf8(rt);
    return JSVariant(std::move(strVal));
  } else if (value.isObject()) {
    auto obj = value.asObject(rt);
    size_t byteOffset = 0;
    size_t byteLength = 0;
    uint8_t *sourceData = nullptr;
    jsi::Function arrayBufferCtor =
        rt.global().getPropertyAsFunction(rt, "ArrayBuffer");
    jsi::Function isViewFn =
        arrayBufferCtor.getPropertyAsFunction(rt, "isView");
    bool isArrayBufferView = isViewFn.call(rt, obj).getBool();

    if (obj.isArrayBuffer(rt)) {
      auto buffer = obj.getArrayBuffer(rt);
      sourceData = buffer.data(rt);
      byteLength = buffer.size(rt);
    } else if (isArrayBufferView) {
      jsi::Object bufferObject = obj.getPropertyAsObject(rt, "buffer");
      auto buffer = bufferObject.getArrayBuffer(rt);

      byteOffset =
          static_cast<size_t>(obj.getProperty(rt, "byteOffset").asNumber());
      byteLength =
          static_cast<size_t>(obj.getProperty(rt, "byteLength").asNumber());

      const size_t bufferSize = buffer.size(rt);
      if (byteOffset > bufferSize || byteLength > bufferSize - byteOffset) {
        throw std::runtime_error("Invalid ArrayBuffer view range");
      }

      sourceData = buffer.data(rt) + byteOffset;
    } else {
      throw std::runtime_error(
          "Object is not an ArrayBuffer or ArrayBuffer view, cannot bind "
          "to SQLite");
    }

    uint8_t *data = new uint8_t[byteLength];
    memcpy(data, sourceData, byteLength);

    return JSVariant(ArrayBuffer{.data = std::shared_ptr<uint8_t[]>{data},
                                 .size = byteLength});
  }

  throw std::runtime_error("Cannot convert JSI value to C++ Variant value");
}

std::vector<std::string> to_string_vec(jsi::Runtime &rt, jsi::Value const &xs) {
  jsi::Array const values = xs.asObject(rt).asArray(rt);
  std::vector<std::string> res;
  for (int ii = 0; ii < values.length(rt); ii++) {
    std::string value = values.getValueAtIndex(rt, ii).asString(rt).utf8(rt);
    res.emplace_back(value);
  }
  return res;
}

std::vector<int> to_int_vec(jsi::Runtime &rt, jsi::Value const &xs) {
  jsi::Array const values = xs.asObject(rt).asArray(rt);
  std::vector<int> res;
  for (int ii = 0; ii < values.length(rt); ii++) {
    int value = static_cast<int>(values.getValueAtIndex(rt, ii).asNumber());
    res.emplace_back(value);
  }
  return res;
}

std::vector<JSVariant> to_variant_vec(jsi::Runtime &rt, jsi::Value const &xs) {
  jsi::Array const values = xs.asObject(rt).asArray(rt);
  size_t arg_length = values.length(rt);

  std::vector<JSVariant> res;
  res.reserve(arg_length);

  for (size_t ii = 0; ii < arg_length; ii++) {
    res.emplace_back(to_variant(rt, values.getValueAtIndex(rt, ii)));
  }

  return res;
}

jsi::Value create_js_rows(jsi::Runtime &rt, const BridgeResult &status) {
  jsi::Object res = jsi::Object(rt);

  res.setProperty(rt, "rowsAffected", status.affectedRows);
  if (status.affectedRows > 0 && status.insertId != 0) {
    res.setProperty(rt, "insertId", jsi::Value(status.insertId));
  }

  size_t row_count = status.rows.size();
  size_t column_count = status.column_names.size();

  if (row_count == 0) {
    res.setProperty(rt, "rows", jsi::Array(rt, 0));
    return res;
  }

  std::vector<jsi::PropNameID> column_prop_ids;
  column_prop_ids.reserve(column_count);
  for (size_t i = 0; i < column_count; i++) {
    column_prop_ids.emplace_back(
        jsi::PropNameID::forUtf8(rt, status.column_names[i]));
  }

  auto rows = jsi::Array(rt, row_count);
  for (int i = 0; i < row_count; i++) {
    auto row = jsi::Object(rt);
    for (int j = 0; j < column_count; j++) {
      row.setProperty(rt, column_prop_ids[j], to_jsi(rt, status.rows[i][j]));
    }
    rows.setValueAtIndex(rt, i, std::move(row));
  }
  res.setProperty(rt, "rows", std::move(rows));

  return res;
}

jsi::Value
create_result(jsi::Runtime &rt, const BridgeResult &status,
              std::vector<DumbHostObject> *results,
              std::shared_ptr<std::vector<SmartHostObject>> metadata) {
  jsi::Object res = jsi::Object(rt);

  res.setProperty(rt, "rowsAffected", status.affectedRows);
  if (status.affectedRows > 0 && status.insertId != 0) {
    res.setProperty(rt, "insertId", jsi::Value(status.insertId));
  }

  size_t rowCount = results->size();

  auto array = jsi::Array(rt, rowCount);
  for (int i = 0; i < rowCount; i++) {
    auto obj = results->at(i);
    array.setValueAtIndex(rt, i,
                          jsi::Object::createFromHostObject(
                              rt, std::make_shared<DumbHostObject>(obj)));
  }
  res.setProperty(rt, "rows", std::move(array));

  size_t column_count = metadata->size();
  auto column_array = jsi::Array(rt, column_count);
  for (int i = 0; i < column_count; i++) {
    auto column = metadata->at(i);
    column_array.setValueAtIndex(
        rt, i,
        jsi::Object::createFromHostObject(
            rt, std::make_shared<SmartHostObject>(column)));
  }
  res.setProperty(rt, "metadata", std::move(column_array));

  return std::move(res);
}

jsi::Value
create_raw_result(jsi::Runtime &rt, const BridgeResult &status,
                  const std::vector<std::vector<JSVariant>> *results) {
  size_t row_count = results->size();
  jsi::Object res(rt);
  jsi::Array raw_rows = jsi::Array(rt, row_count);
  for (int i = 0; i < row_count; i++) {
    auto row = results->at(i);
    auto array = jsi::Array(rt, row.size());
    for (int j = 0; j < row.size(); j++) {
      array.setValueAtIndex(rt, j, to_jsi(rt, row[j]));
    }
    raw_rows.setValueAtIndex(rt, i, array);
  }

  size_t column_count = status.column_names.size();
  jsi::Array column_names = jsi::Array(rt, column_count);
  for (int i = 0; i < column_count; i++) {
    column_names.setValueAtIndex(
        rt, i, jsi::String::createFromUtf8(rt, status.column_names.at(i)));
  }

  res.setProperty(rt, "rowsAffected", status.affectedRows);
  res.setProperty(rt, "insertId", status.insertId);
  res.setProperty(rt, "rawRows", std::move(raw_rows));
  res.setProperty(rt, "columnNames", std::move(column_names));

  return res;
}

void to_batch_arguments(jsi::Runtime &rt, jsi::Array const &tuples,
                        std::vector<BatchArguments> *commands) {
  for (int i = 0; i < tuples.length(rt); i++) {
    const jsi::Array &tuple =
        tuples.getValueAtIndex(rt, i).asObject(rt).asArray(rt);
    const size_t length = tuple.length(rt);
    if (length == 0) {
      continue;
    }

    const std::string query =
        tuple.getValueAtIndex(rt, 0).asString(rt).utf8(rt);
    if (length == 1) {
      commands->push_back({query});
      continue;
    }

    const jsi::Value &tuple_params = tuple.getValueAtIndex(rt, 1);

    if (!tuple_params.isUndefined() && tuple_params.asObject(rt).isArray(rt) &&
        tuple_params.asObject(rt).asArray(rt).length(rt) > 0 &&
        tuple_params.asObject(rt)
            .asArray(rt)
            .getValueAtIndex(rt, 0)
            .isObject()) {
      // The params for this tuple is an array itself
      // The query should repeat for each element in the array
      const jsi::Array &params_array = tuple_params.asObject(rt).asArray(rt);
      for (int x = 0; x < params_array.length(rt); x++) {
        const jsi::Value &p = params_array.getValueAtIndex(rt, x);
        auto params = std::vector<JSVariant>(to_variant_vec(rt, p));
        commands->push_back({query, params});
      }
    } else {
      auto params = std::vector<JSVariant>(to_variant_vec(rt, tuple_params));
      commands->push_back({query, params});
    }
  }
}

#ifndef OP_SQLITE_USE_LIBSQL
BatchResult import_sql_file(sqlite3 *db, std::string path) {
  std::string line;
  std::ifstream sqFile(path);
  if (!sqFile.is_open()) {
    throw std::runtime_error("Could not open file: " + path);
  }

  // sqFile is closed by its destructor, on success and on failure alike
  return run_in_transaction(
      [db](const char *sql) { opsqlite_execute(db, sql, nullptr); },
      [db]() -> std::optional<bool> { return opsqlite_in_transaction(db); },
      "BEGIN EXCLUSIVE TRANSACTION",
      [&]() {
        int affectedRows = 0;
        int commands = 0;
        while (std::getline(sqFile, line, '\n')) {
          if (!line.empty()) {
            auto result = opsqlite_execute(db, line, nullptr);
            affectedRows += result.affectedRows;
            commands++;
          }
        }
        return BatchResult{"", affectedRows, commands};
      });
}
#endif

bool folder_exists(const std::string &name) {
  struct stat buffer;
  return (stat(name.c_str(), &buffer) == 0);
}

bool file_exists(const std::string &path) {
  struct stat buffer;
  return (stat(path.c_str(), &buffer) == 0);
}

void remove_db_files(const std::string &path) {
  remove(path.c_str());
  for (const char *suffix : {"-wal", "-shm", "-journal"}) {
    remove((path + suffix).c_str());
  }
}

jsi::Value create_js_error(jsi::Runtime &rt, const std::string &message,
                           int code, int extended_code) {
  auto error_ctr = rt.global().getPropertyAsFunction(rt, "Error");
  auto error =
      error_ctr.callAsConstructor(rt, jsi::String::createFromUtf8(rt, message))
          .asObject(rt);

  if (code >= 0) {
    error.setProperty(rt, "code", jsi::Value(code));
    error.setProperty(rt, "extendedCode", jsi::Value(extended_code));
  }

  return error;
}

void throw_js_error(jsi::Runtime &rt, const SQLiteError &error) {
  throw jsi::JSError(
      rt, create_js_error(rt, error.what(), error.code, error.extended_code));
}

void log_to_console(jsi::Runtime &runtime, const std::string &message) {
  auto console = runtime.global().getPropertyAsObject(runtime, "console");
  auto log = console.getPropertyAsFunction(runtime, "log");
  log.call(runtime, jsi::String::createFromUtf8(runtime, message));
}

/// Rejects a promisified call from the worker thread.
///
/// `resolve` is captured in the invokeAsync lambda alongside `reject` so it is
/// disposed on the JS thread. A negative `code` means the failure did not come
/// from SQLite and carries no result codes.
static void reject_with(const std::shared_ptr<react::CallInvoker> &invoker,
                        const std::shared_ptr<std::atomic<bool>> &alive,
                        const std::shared_ptr<jsi::Value> &resolve,
                        const std::shared_ptr<jsi::Value> &reject,
                        std::string message, int code, int extended_code) {
  if (alive != nullptr && !alive->load()) {
    return;
  }

  invoker->invokeAsync([message = std::move(message), code, extended_code,
                        resolve, reject](jsi::Runtime &rt) {
    reject->asObject(rt).asFunction(rt).call(
        rt, create_js_error(rt, message, code, extended_code));
  });
}

std::string database_closed_message(const char *function_name) {
  return std::string("[op-sqlite][") + function_name + "] database is closed";
}

jsi::Value
promisify(jsi::Runtime &rt, const char *function_name,
          std::shared_ptr<WorkerThread> worker_thread,
          std::function<std::any()> lambda,
          std::function<jsi::Value(jsi::Runtime &rt, std::any result)>
              resolve_callback) {
  auto promise_constructor = rt.global().getPropertyAsFunction(rt, "Promise");

  auto executor = HFN4(lambda = std::move(lambda),
                       resolve_callback = std::move(resolve_callback),
                       worker_thread, function_name) {
    auto resolve = std::make_shared<jsi::Value>(rt, args[0]);
    auto reject = std::make_shared<jsi::Value>(rt, args[1]);

    // Bind this generation's invoker and liveness flag here, on the JS thread,
    // while the promise is being constructed. Reading the process globals from
    // the worker instead lets a task queued by a torn-down runtime post into
    // the runtime that replaced it, and then call asFunction() on a jsi::Value
    // that belongs to the dead one.
    auto invoker = opsqlite::invoker;
    auto alive = opsqlite::generation_alive;

    auto task = [lambda = lambda, resolve_callback = resolve_callback,
                 resolve = std::move(resolve), reject = std::move(reject),
                 invoker, alive]() {
      if (invoker == nullptr) {
        return;
      }

      try {
        std::any result = lambda();

        // This generation is gone. Posting now would schedule onto a runtime
        // that is being torn down, where asFunction() sees an already
        // invalidated PointerValue.
        if (alive != nullptr && !alive->load()) {
          return;
        }

        // reject is also captured in the invokeAsync lambda
        // so it can be safely disposed on the JS thread
        invoker->invokeAsync(
            [result = std::move(result), resolve = resolve, reject = reject,
             resolve_callback = resolve_callback](jsi::Runtime &rt) mutable {
              auto jsi_result = resolve_callback(rt, std::move(result));
              resolve->asObject(rt).asFunction(rt).call(rt, jsi_result);
            });
      } catch (SQLiteError &e) {
        // Caught ahead of runtime_error, its base class, so the SQLite result
        // codes make it onto the rejected Error.
        reject_with(invoker, alive, resolve, reject, e.what(), e.code,
                    e.extended_code);
      } catch (std::runtime_error &e) {
        // On Android RN is broken and does not correctly match
        // runtime_error to the generic exception We have to
        // explicitly catch it
        // https://github.com/facebook/react-native/issues/48027
        reject_with(invoker, alive, resolve, reject, e.what(), -1, -1);
      } catch (std::exception &exc) {
        reject_with(invoker, alive, resolve, reject, exc.what(), -1, -1);
      }
    };

    try {
      worker_thread->queue_work(task);
    } catch (const WorkerThreadStoppedError &) {
      // Thrown from the executor, so the promise rejects with the same error
      // as every other call on a closed database.
      throw std::runtime_error(database_closed_message(function_name));
    }

    return jsi::Value(nullptr);
  });

  auto promise = promise_constructor.callAsConstructor(rt, executor);
  return promise;
}

} // namespace opsqlite
