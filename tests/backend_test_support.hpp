#pragma once

// Shared helpers for the offline Windows-backend tests. Nothing here touches a device.

#include "webcam_interface/windows_backend.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace backend_test {

using namespace webcam_interface;
using namespace webcam_interface::windows;
using namespace std::chrono_literals;

class TestFailure final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

inline void check(bool condition, const char* text, int line) {
    if (!condition) {
        throw TestFailure("line " + std::to_string(line) + ": " + text);
    }
}

#define CHECK(expression) \
    ::backend_test::check(static_cast<bool>(expression), #expression, __LINE__)
#define CHECK_EQ(actual, expected) \
    ::backend_test::check((actual) == (expected), #actual " == " #expected, __LINE__)

template <typename Predicate>
void wait_until(Predicate predicate, const char* failure) {
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            throw TestFailure(failure);
        }
        std::this_thread::sleep_for(1ms);
    }
}

// Destroying a service waits for cleanup, possibly forever. When a check fails, or when a test
// expects cleanup to stay unconfirmed, the service is deliberately left alive until process exit.
class TestService {
public:
    explicit TestService(std::shared_ptr<BackendPlatform> platform)
        : service_(std::make_unique<CaptureService>(std::move(platform))) {}
    TestService(const TestService&) = delete;
    TestService& operator=(const TestService&) = delete;
    ~TestService() {
        if (std::uncaught_exceptions() > 0) {
            keep_until_process_exit();
        }
    }

    void keep_until_process_exit() noexcept { static_cast<void>(service_.release()); }
    void destroy() { service_.reset(); }

    [[nodiscard]] auto begin_enumeration() { return service_->begin_enumeration(); }
    [[nodiscard]] auto catalog() const { return service_->catalog(); }
    [[nodiscard]] auto start(DeviceToken token, const CaptureOptions& options = {}) {
        return service_->start(token, options);
    }
    [[nodiscard]] auto stop(std::int64_t id) { return service_->stop(id); }
    [[nodiscard]] auto snapshot(std::optional<MonotonicClock::time_point> now = std::nullopt) const {
        return service_->snapshot(now);
    }
    [[nodiscard]] auto take_latest() { return service_->take_latest(); }

private:
    std::unique_ptr<CaptureService> service_;
};

inline CatalogSnapshot enumerate_devices(TestService& service) {
    const auto request = service.begin_enumeration();
    CHECK(request);
    wait_until([&service]() {
        return service.catalog().state != CatalogState::in_progress;
    }, "Device enumeration did not finish.");
    auto result = service.catalog();
    CHECK_EQ(result.request_id, *request.value);
    return result;
}

inline std::int64_t start_service(TestService& service) {
    const auto catalog = enumerate_devices(service);
    CHECK(catalog.state == CatalogState::ready);
    CHECK(!catalog.devices.empty());
    const auto started = service.start(catalog.devices.front().token);
    CHECK(started);
    return *started.value;
}

inline void wait_for_state(TestService& service, CaptureState state, const char* failure) {
    wait_until([&service, state]() {
        const auto value = service.snapshot();
        return value.state == state && value.cleanup_confirmed;
    }, failure);
}

// The session must stay Stopping with cleanup unconfirmed, and must block all new work.
inline void check_unconfirmed(TestService& service) {
    std::this_thread::sleep_for(100ms);
    const auto value = service.snapshot();
    CHECK(value.state == CaptureState::stopping);
    CHECK(!value.cleanup_confirmed);
    CHECK(!service.start(DeviceToken{1, 0}));
    CHECK(!service.begin_enumeration());
}

struct TestCase {
    const char* name;
    void (*run)();
};

// No argument: run all. One name: run that case. "--check-registered" and names: compare the
// names registered with CTest against the cases in this program.
inline int run_tests(std::span<const TestCase> tests, int argc, char** argv) {
    std::cout << std::unitbuf;
    if (argc >= 2 && std::string_view{argv[1]} == "--check-registered") {
        bool matches = static_cast<std::size_t>(argc - 2) == tests.size();
        for (const auto& test : tests) {
            matches = matches && std::any_of(argv + 2, argv + argc, [&test](const char* name) {
                return std::string_view{name} == test.name;
            });
        }
        std::cout << (matches ? "Every test case is registered.\n" : "CTest registration differs.\n");
        return matches ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    std::size_t executed{};
    std::size_t passed{};
    for (const auto& test : tests) {
        if (argc >= 2 && std::string_view{argv[1]} != test.name) {
            continue;
        }
        ++executed;
        std::cout << "[RUN ] " << test.name << '\n';
        try {
            test.run();
            ++passed;
            std::cout << "[PASS] " << test.name << '\n';
        } catch (const std::exception& exception) {
            std::cout << "[FAIL] " << test.name << ": " << exception.what() << '\n';
        }
    }
    std::cout << passed << '/' << executed << " test groups passed.\n";
    return executed != 0 && passed == executed ? EXIT_SUCCESS : EXIT_FAILURE;
}

} // namespace backend_test
