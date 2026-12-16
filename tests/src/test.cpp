#include <boost/ut.hpp>
#include <cstdlib>
#include <dlfcn.h>
#include <future>
#include <pqrs/osx/iokit_hid_manager.hpp>
#include <pqrs/thread_wait.hpp>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <type_traits>

namespace {
class test_dispatcher_client final {
  class client final : public pqrs::dispatcher::dispatcher_client {
  public:
    explicit client(std::weak_ptr<pqrs::dispatcher::dispatcher> dispatcher)
        : dispatcher_client(std::move(dispatcher)) {
    }
    using dispatcher_client::detach_from_dispatcher;

    ~client() override {
      detach_from_dispatcher();
    }
  };

public:
  explicit test_dispatcher_client(std::shared_ptr<pqrs::dispatcher::dispatcher> dispatcher)
      : dispatcher_(std::move(dispatcher)) {
    reattach();
  }

  void reattach() {
    client_ = std::make_unique<client>(dispatcher_);
  }

  bool enqueue(std::function<void()> function,
               pqrs::dispatcher::time_point when = pqrs::dispatcher::dispatcher::when_immediately()) {
    return client_->enqueue_to_dispatcher(std::move(function), when);
  }

  void detach(std::function<void()> function = {}) {
    client_->detach_from_dispatcher(std::move(function));
  }

private:
  std::shared_ptr<pqrs::dispatcher::dispatcher> dispatcher_;
  std::unique_ptr<client> client_;
};

std::atomic<std::promise<void>*> port_retry_observed{nullptr};
std::atomic<unsigned> port_attempts{0};
unsigned device_attempts = 0;
thread_local int number_creation_failure_after = -1;
thread_local int property_list_copy_failure_after = -1;

} // namespace

// Override only the failure cases under test and forward other calls to IOKit.
extern "C" CFNumberRef CFNumberCreate(CFAllocatorRef allocator, CFNumberType type, const void* value) {
  if (number_creation_failure_after >= 0 && number_creation_failure_after-- == 0) {
    return nullptr;
  }

  static const auto create = reinterpret_cast<decltype(&CFNumberCreate)>(dlsym(RTLD_NEXT, "CFNumberCreate"));
  return create(allocator, type, value);
}

extern "C" CFPropertyListRef CFPropertyListCreateDeepCopy(CFAllocatorRef allocator,
                                                          CFPropertyListRef property_list,
                                                          CFOptionFlags mutability_option) {
  if (property_list_copy_failure_after >= 0 && property_list_copy_failure_after-- == 0) {
    return nullptr;
  }

  static const auto create = reinterpret_cast<decltype(&CFPropertyListCreateDeepCopy)>(dlsym(RTLD_NEXT, "CFPropertyListCreateDeepCopy"));
  return create(allocator, property_list, mutability_option);
}

extern "C" IONotificationPortRef IONotificationPortCreate(mach_port_t port) {
  if (auto observed = port_retry_observed.load()) {
    switch (++port_attempts) {
      case 1:
        return nullptr;
      case 3:
        observed->set_value();
        break;
    }
  }

  static const auto create = reinterpret_cast<decltype(&IONotificationPortCreate)>(dlsym(RTLD_NEXT, "IONotificationPortCreate"));
  return create(port);
}

extern "C" IOHIDDeviceRef IOHIDDeviceCreate(CFAllocatorRef allocator, io_service_t service) {
  if (service == IO_OBJECT_NULL) {
    if (++device_attempts == 1) {
      return nullptr;
    }
    // Consumers in this test only retain and release the opaque CF object.
    return reinterpret_cast<IOHIDDeviceRef>(const_cast<void*>(CFRetain(kCFBooleanTrue)));
  }

  static const auto create = reinterpret_cast<decltype(&IOHIDDeviceCreate)>(dlsym(RTLD_NEXT, "IOHIDDeviceCreate"));
  return create(allocator, service);
}

namespace pqrs::osx {
struct iokit_hid_manager_test_access final {
  static void add_device(iokit_hid_manager& manager, iokit_registry_entry_id::value_t id) {
    auto device = std::make_shared<iokit_hid_manager::device_state>();
    device->matching_monitors.insert(0);
    manager.callback_state_->devices_.emplace(id, std::move(device));
  }

  static void notify_matched(iokit_hid_manager& manager, iokit_registry_entry_id::value_t id) {
    auto state = manager.callback_state_;
    if (auto it = state->devices_.find(id); it != state->devices_.end()) {
      state->notify_device_matched(id, *it->second);
    }
  }

  static void schedule_matched(iokit_hid_manager& manager, iokit_registry_entry_id::value_t id) {
    auto state = manager.callback_state_;
    auto [it, inserted] = state->devices_.emplace(id, std::make_shared<iokit_hid_manager::device_state>());
    state->schedule_device_matched(id, it->second);
  }

  static void service_matched(iokit_hid_manager& manager, iokit_registry_entry_id::value_t id, size_t monitor_index = 0) {
    auto state = manager.callback_state_;
    state->service_matched(monitor_index, id, {});
  }

  static void notify_terminated(iokit_hid_manager& manager, iokit_registry_entry_id::value_t id, size_t monitor_index = 0) {
    auto state = manager.callback_state_;
    state->service_terminated(monitor_index, id);
  }

  static CFDictionaryRef matching_dictionary(const iokit_hid_manager& manager) {
    return *manager.matching_dictionaries_.front();
  }

  static void notify_error(iokit_hid_manager& manager, const std::string& message, kern_return result) {
    auto state = manager.callback_state_;
    state->notify_error(message, result);
  }

  static std::function<void()> retained_error_notification(iokit_hid_manager& manager) {
    auto state = manager.callback_state_;
    return [state] {
      state->notify_error("late error", kIOReturnError);
    };
  }

  static bool match_recorded(const iokit_hid_manager& manager, iokit_registry_entry_id::value_t id) {
    auto it = manager.callback_state_->devices_.find(id);
    return it != manager.callback_state_->devices_.end() && it->second->matched;
  }
};
} // namespace pqrs::osx

int main() {
  using namespace boost::ut;
  using namespace boost::ut::literals;

  static_assert(!std::is_convertible_v<pqrs::osx::iokit_hid_manager*, pqrs::dispatcher::dispatcher_client*>);

  "matching dictionary factories fail without returning incomplete criteria"_test = [] {
    using namespace pqrs::osx;
    namespace hid = pqrs::hid;
    auto matching = iokit_hid_manager::make_matching_dictionary(hid::usage_page::generic_desktop,
                                                                hid::usage::generic_desktop::keyboard);
    expect(matching);
    expect(CFDictionaryContainsKey(*matching, CFSTR(kIOHIDDeviceUsagePageKey)));
    expect(CFDictionaryContainsKey(*matching, CFSTR(kIOHIDDeviceUsageKey)));

    number_creation_failure_after = 0;
    expect(!iokit_hid_manager::make_matching_dictionary(hid::usage_page::generic_desktop,
                                                        hid::usage::generic_desktop::keyboard));
    number_creation_failure_after = 1;
    expect(!iokit_hid_manager::make_matching_dictionary(hid::usage_page::generic_desktop,
                                                        hid::usage::generic_desktop::keyboard));
    number_creation_failure_after = 0;
    expect(!iokit_hid_manager::make_matching_dictionary(hid::usage_page::generic_desktop));
    number_creation_failure_after = -1;
  };

  "async_start reports a rejected dispatcher request"_test = [] {
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(
        std::make_shared<pqrs::dispatcher::hardware_time_source>());
    dispatcher->terminate();
    auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>();
    {
      auto manager = pqrs::osx::iokit_hid_manager::make(dispatcher, run_loop_thread, {}, {});
      expect(static_cast<bool>(manager));
      expect(!manager->async_start());
    }
    run_loop_thread->terminate();
  };

  "make validates and copies matching dictionaries"_test = [] {
    using namespace pqrs::osx;
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>();

    auto dictionary = pqrs::cf::adopt_cf_ptr(IOServiceMatching("pqrs_iokit_hid_manager_test"));
    pqrs::cf::cf_ptr<CFDictionaryRef> matching(*dictionary);
    {
      auto manager = iokit_hid_manager::make(dispatcher, run_loop_thread, {nullptr, matching}, {});
      expect(static_cast<bool>(manager));

      property_list_copy_failure_after = 0;
      expect(!iokit_hid_manager::make(dispatcher, run_loop_thread, {matching}, {}));
      property_list_copy_failure_after = 1;
      expect(!iokit_hid_manager::make(dispatcher, run_loop_thread, {matching, matching}, {}));
      property_list_copy_failure_after = -1;

      auto invalid_value = pqrs::cf::adopt_cf_ptr(CFSetCreate(kCFAllocatorDefault, nullptr, 0, &kCFTypeSetCallBacks));
      CFDictionarySetValue(*dictionary, CFSTR("invalid value"), *invalid_value);

      const auto snapshot = iokit_hid_manager_test_access::matching_dictionary(*manager);
      expect(!CFDictionaryContainsKey(snapshot, CFSTR("invalid value")));
      expect(!iokit_hid_manager::make(dispatcher, run_loop_thread, {matching}, {}));

      expect(manager->async_start());
    }
    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "a device stays matched until the last monitor reports termination"_test = [] {
    using namespace pqrs::osx;
    using namespace std::chrono_literals;
    auto time_source = std::make_shared<pqrs::dispatcher::pseudo_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>();

    const auto id = iokit_registry_entry_id::value_t(1);
    size_t matches = 0;
    size_t terminations = 0;
    {
      auto manager = iokit_hid_manager::make(dispatcher, run_loop_thread, {}, {
                                                                                  .device_matched = [&](auto, const auto&) {
                                                                                    ++matches;
                                                                                  },
                                                                                  .device_terminated = [&](auto) {
                                                                                    ++terminations;
                                                                                  },
                                                                              },
                                             1s);
      using test_access = iokit_hid_manager_test_access;

      test_dispatcher_client object_id(dispatcher);
      object_id.detach([&] {
        device_attempts = 1; // The IOKit test double succeeds immediately.
        test_access::service_matched(*manager, id, 0);
        test_access::service_matched(*manager, id, 1);
        test_access::service_matched(*manager, id, 1);
      });

      object_id.reattach();
      const auto match_time = pqrs::dispatcher::time_point(1s);
      auto matched = pqrs::make_thread_wait();
      object_id.enqueue([matched] {
        matched->notify();
      },
                        match_time);
      time_source->set_now(match_time);
      dispatcher->invoke();
      matched->wait_notice();
      expect(eq(matches, size_t{1}));

      object_id.detach([&] {
        test_access::notify_terminated(*manager, id, 0);
        test_access::notify_terminated(*manager, id, 0);
      });
      expect(eq(terminations, size_t{0}));

      object_id.reattach();
      object_id.detach([&] {
        test_access::notify_terminated(*manager, id, 1);
      });
      expect(eq(terminations, size_t{1}));
      expect(eq(device_attempts, 2u));
    }

    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "iokit_hid_manager records device state before notifying callbacks"_test = [] {
    using namespace pqrs::osx;
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>();
    using test_access = iokit_hid_manager_test_access;
    const auto announced_id = iokit_registry_entry_id::value_t(1);
    const auto unannounced_id = iokit_registry_entry_id::value_t(2);
    bool match_recorded_during_callback = false;
    bool match_cleared_during_callback = false;
    size_t match_count = 0;
    size_t termination_count = 0;
    size_t error_count = 0;
    bool error_payload_received = false;

    {
      iokit_hid_manager* manager_ptr = nullptr;
      auto manager = iokit_hid_manager::make(dispatcher, run_loop_thread, {}, {
                                                                                  .device_matched = [&](auto id, const auto&) {
                                                                                    ++match_count;
                                                                                    match_recorded_during_callback = id == announced_id && test_access::match_recorded(*manager_ptr, id);
                                                                                  },
                                                                                  .device_terminated = [&](auto id) {
                                                                                    ++termination_count;
                                                                                    match_cleared_during_callback = id == announced_id && !test_access::match_recorded(*manager_ptr, id);
                                                                                  },
                                                                                  .error_occurred = [&](const auto& message, auto result) {
                                                                                    ++error_count;
                                                                                    error_payload_received = message == "test error" && result.get() == kIOReturnError && dispatcher->dispatcher_thread();
                                                                                  },
                                                                              });
      manager_ptr = manager.get();

      test_dispatcher_client object_id(dispatcher);
      // Run the synthetic notifications on the dispatcher and wait for them to finish.
      object_id.detach([&] {
        test_access::add_device(*manager, announced_id);
        test_access::notify_matched(*manager, announced_id);
        test_access::notify_terminated(*manager, announced_id);
        test_access::notify_terminated(*manager, announced_id);

        test_access::add_device(*manager, unannounced_id);
        test_access::notify_terminated(*manager, unannounced_id);
        test_access::notify_matched(*manager, unannounced_id);
        test_access::notify_error(*manager, "test error", kIOReturnError);
      });
    }

    expect(match_recorded_during_callback);
    expect(match_cleared_during_callback);
    expect(eq(match_count, size_t{1}));
    expect(eq(termination_count, size_t{1}));
    expect(eq(error_count, size_t{1}));
    expect(error_payload_received);

    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "destruction waits for a running handler and rejects later notifications"_test = [] {
    using namespace std::chrono_literals;
    using namespace pqrs::osx;
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>();

    std::promise<void> entered;
    std::promise<void> release;
    auto may_return = release.get_future();
    size_t calls = 0;
    auto manager = iokit_hid_manager::make(dispatcher, run_loop_thread,
                                           std::vector<pqrs::cf::cf_ptr<CFDictionaryRef>>{},
                                           iokit_hid_manager::handlers{
                                               .error_occurred = [&](const auto&, auto) {
                                                 ++calls;
                                                 entered.set_value();
                                                 may_return.wait();
                                               },
                                           });
    auto late_notification = iokit_hid_manager_test_access::retained_error_notification(*manager);
    test_dispatcher_client object_id(dispatcher);
    object_id.enqueue([&] {
      iokit_hid_manager_test_access::notify_error(*manager, "test error", kIOReturnError);
    });
    entered.get_future().wait();

    std::promise<void> destroyed;
    auto destruction = destroyed.get_future();
    std::thread destroyer([&] {
      manager.reset();
      destroyed.set_value();
    });
    const auto returned_while_handler_runs = destruction.wait_for(100ms) == std::future_status::ready;
    release.set_value();
    if (!expect(destruction.wait_for(5s) == std::future_status::ready)) {
      std::abort();
    }
    destroyer.join();
    expect(!returned_while_handler_runs);

    object_id.detach([&] {
      late_notification();
    });
    expect(eq(calls, size_t{1}));

    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "notification handler exceptions propagate"_test = [] {
    using namespace pqrs::osx;
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>();
    {
      auto manager = iokit_hid_manager::make(dispatcher, run_loop_thread, {}, {
                                                                                  .error_occurred = [](const auto&, auto) {
                                                                                    throw std::runtime_error("first");
                                                                                  },
                                                                              });

      bool caught_first = false;
      test_dispatcher_client object_id(dispatcher);
      object_id.detach([&] {
        try {
          iokit_hid_manager_test_access::notify_error(*manager, "test error", kIOReturnError);
        } catch (const std::runtime_error& e) {
          caught_first = std::string_view(e.what()) == "first";
        } catch (...) {
        }
      });

      expect(caught_first);
    }
    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "a delayed match from a destroyed manager is discarded"_test = [] {
    using namespace pqrs::osx;
    using namespace std::chrono_literals;
    auto time_source = std::make_shared<pqrs::dispatcher::pseudo_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>();
    {
      std::vector<pqrs::dispatcher::time_point> match_times;
      auto make_manager = [&] {
        return iokit_hid_manager::make(dispatcher, run_loop_thread,
                                       std::vector<pqrs::cf::cf_ptr<CFDictionaryRef>>{},
                                       iokit_hid_manager::handlers{
                                           .device_matched = [&](auto, const auto&) {
                                             match_times.push_back(time_source->now());
                                           },
                                       },
                                       10s);
      };
      auto manager = make_manager();
      const auto id = iokit_registry_entry_id::value_t(1);
      test_dispatcher_client object_id(dispatcher);

      // The barrier runs after all tasks already queued for this time.
      auto run_at = [&](pqrs::dispatcher::time_point when, auto function) {
        auto done = pqrs::make_thread_wait();
        object_id.enqueue([&, done] {
          function();
          done->notify();
        },
                          when);
        time_source->set_now(when);
        dispatcher->invoke();
        done->wait_notice();
      };

      expect(manager->async_start());
      run_at(pqrs::dispatcher::time_point(1s), [&] {
        iokit_hid_manager_test_access::schedule_matched(*manager, id);
      });
      manager.reset();
      manager = make_manager();
      expect(manager->async_start());
      run_at(pqrs::dispatcher::time_point(3s), [&] {
        iokit_hid_manager_test_access::schedule_matched(*manager, id);
      });

      run_at(pqrs::dispatcher::time_point(11s), [] {});
      expect(match_times.empty());
      const auto new_match_time = pqrs::dispatcher::time_point(13s);
      run_at(new_match_time, [] {});
      expect(match_times == std::vector{new_match_time});

      object_id.detach();
    }
    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "a monitor that failed during initial setup retries automatically"_test = [] {
    using namespace std::chrono_literals;
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>();
    const auto matching = pqrs::cf::adopt_cf_ptr(static_cast<CFDictionaryRef>(IOServiceMatching("pqrs_iokit_hid_manager_test")));

    {
      std::promise<void> retry_observed;
      auto retry = retry_observed.get_future();
      port_attempts = 0;
      port_retry_observed.store(&retry_observed);
      size_t error_count = 0;
      auto manager = pqrs::osx::iokit_hid_manager::make(dispatcher, run_loop_thread, {matching, matching}, {
                                                                                                               .error_occurred = [&](const auto& message, auto) {
                                                                                                                 if (message.find("IONotificationPortCreate") != std::string::npos) {
                                                                                                                   ++error_count;
                                                                                                                 }
                                                                                                               },
                                                                                                           });
      expect(manager->async_start());
      const auto retry_status = retry.wait_for(5s);
      port_retry_observed.store(nullptr);

      expect(retry_status == std::future_status::ready);
      expect(eq(port_attempts.load(), 3u));
      expect(eq(error_count, size_t{1}));
    }

    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "destroying cancels a pending monitor start retry"_test = [] {
    using namespace std::chrono_literals;
    auto time_source = std::make_shared<pqrs::dispatcher::pseudo_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>();
    const auto matching = pqrs::cf::adopt_cf_ptr(static_cast<CFDictionaryRef>(IOServiceMatching("pqrs_iokit_hid_manager_test")));

    {
      std::promise<void> unexpected_retry;
      port_attempts = 0;
      port_retry_observed.store(&unexpected_retry);
      auto failed = pqrs::make_thread_wait();
      auto manager = pqrs::osx::iokit_hid_manager::make(dispatcher, run_loop_thread,
                                                        std::vector<pqrs::cf::cf_ptr<CFDictionaryRef>>{matching},
                                                        pqrs::osx::iokit_hid_manager::handlers{
                                                            .error_occurred = [failed](const auto&, auto) {
                                                              failed->notify();
                                                            },
                                                        });
      expect(manager->async_start());
      failed->wait_notice();

      // Wait until the run loop posted the failed start result and the
      // dispatcher had a chance to schedule its retry.
      auto loop_barrier = pqrs::make_thread_wait();
      run_loop_thread->enqueue(^{ loop_barrier->notify(); });
      loop_barrier->wait_notice();
      test_dispatcher_client object_id(dispatcher);
      auto dispatcher_barrier = pqrs::make_thread_wait();
      object_id.enqueue([dispatcher_barrier] {
        dispatcher_barrier->notify();
      });
      dispatcher_barrier->wait_notice();

      manager.reset();

      const auto after_retry = pqrs::dispatcher::time_point(2s);
      time_source->set_now(after_retry);
      auto checked = pqrs::make_thread_wait();
      object_id.enqueue([checked] {
        checked->notify();
      },
                        after_retry);
      checked->wait_notice();
      auto loop_checked = pqrs::make_thread_wait();
      run_loop_thread->enqueue(^{ loop_checked->notify(); });
      loop_checked->wait_notice();
      port_retry_observed.store(nullptr);

      expect(eq(port_attempts.load(), 1u));
      object_id.detach();
    }

    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "HID device creation is retried without another service notification"_test = [] {
    using namespace pqrs::osx;
    using namespace std::chrono_literals;
    using pqrs::dispatcher::time_point;
    auto time_source = std::make_shared<pqrs::dispatcher::pseudo_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>();

    {
      const auto id = iokit_registry_entry_id::value_t(1);
      size_t matches = 0;
      size_t errors = 0;
      auto manager = iokit_hid_manager::make(dispatcher, run_loop_thread, {}, {
                                                                                  .device_matched = [&](auto matched_id, const auto& device) {
                                                                                    if (matched_id == id && device) {
                                                                                      ++matches;
                                                                                    }
                                                                                  },
                                                                                  .error_occurred = [&](const auto& message, auto result) {
                                                                                    if (message.find("IOHIDDeviceCreate") != std::string::npos && result.get() == kIOReturnError) {
                                                                                      ++errors;
                                                                                    }
                                                                                  },
                                                                              },
                                             100ms);
      test_dispatcher_client object_id(dispatcher);
      auto run_at = [&](auto when, auto function) {
        auto done = pqrs::make_thread_wait();
        object_id.enqueue([&, done] {
          function();
          done->notify();
        },
                          when);
        time_source->set_now(when);
        dispatcher->invoke();
        done->wait_notice();
      };

      run_at(time_point(1s), [&] {
        device_attempts = 0;
        iokit_hid_manager_test_access::service_matched(*manager, id);
      });
      expect(eq(errors, size_t{1}));
      expect(eq(matches, size_t{0}));

      run_at(time_point(2s), [] {});
      expect(eq(device_attempts, 2u));
      expect(eq(matches, size_t{0}));
      run_at(time_point(2100ms), [] {});
      expect(eq(matches, size_t{1}));
      expect(eq(errors, size_t{1}));

      run_at(time_point(3s), [&] {
        device_attempts = 0;
        const auto disconnected_id = iokit_registry_entry_id::value_t(2);
        iokit_hid_manager_test_access::service_matched(*manager, disconnected_id);
        iokit_hid_manager_test_access::notify_terminated(*manager, disconnected_id);
      });
      run_at(time_point(4s), [] {});
      expect(eq(device_attempts, 1u));
      object_id.detach();
    }

    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "iokit_hid_manager stress testing"_test = [] {
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>();

    test_dispatcher_client object_id(dispatcher);

    for (int i = 0; i < 10000; ++i) {
      if (i % 100 == 0) {
        std::cout << "." << std::flush;
      }

      std::vector<pqrs::cf::cf_ptr<CFDictionaryRef>> matching_dictionaries;

      auto matching_dictionary = pqrs::cf::adopt_cf_ptr(static_cast<CFDictionaryRef>(IOServiceMatching(kIOHIDDeviceKey)));
      expect(matching_dictionary);
      matching_dictionaries.emplace_back(matching_dictionary);

      auto hid_manager = pqrs::osx::iokit_hid_manager::make(dispatcher,
                                                            run_loop_thread,
                                                            matching_dictionaries,
                                                            pqrs::osx::iokit_hid_manager::handlers{
                                                                .device_matched = [](auto, const auto&) {},
                                                                .device_terminated = [](auto) {},
                                                            });

      expect(hid_manager->async_start());

      // wait until iokit_hid_manager is started.
      {
        auto wait = pqrs::make_thread_wait();

        object_id.enqueue(
            [wait] {
              wait->notify();
            });

        wait->wait_notice();
      }

      hid_manager = nullptr;
    }

    std::cout << std::endl;

    object_id.detach();

    run_loop_thread->terminate();
    run_loop_thread = nullptr;

    dispatcher->terminate();
    dispatcher = nullptr;
  };

  return 0;
}
