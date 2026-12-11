#include <boost/ut.hpp>
#include <cstdlib>
#include <dlfcn.h>
#include <future>
#include <pqrs/osx/iokit_hid_manager.hpp>
#include <stdexcept>
#include <string_view>
#include <type_traits>

namespace {
std::atomic<std::promise<void>*> port_retry_observed{nullptr};
std::atomic<unsigned> port_attempts{0};
unsigned device_attempts = 0;

struct port_shutdown_gate final {
  unsigned destroy_count{0};
  std::shared_ptr<pqrs::thread_wait> entered = pqrs::make_thread_wait();
  std::shared_ptr<pqrs::thread_wait> resume = pqrs::make_thread_wait();
};

std::atomic<port_shutdown_gate*> paused_port_shutdown{nullptr};

void stop_and_wait(pqrs::osx::iokit_hid_manager& manager) {
  auto stopped = pqrs::make_thread_wait();
  if (!manager.async_stop([stopped] {
        stopped->notify();
      })) {
    std::abort();
  }
  stopped->wait_notice();
}
} // namespace

// Override only the failure cases under test and forward other calls to IOKit.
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

extern "C" void IONotificationPortDestroy(IONotificationPortRef port) {
  if (auto gate = paused_port_shutdown.load(); gate && ++gate->destroy_count == 2) {
    gate->entered->notify();
    gate->resume->wait_notice();
  }

  static const auto destroy = reinterpret_cast<decltype(&IONotificationPortDestroy)>(dlsym(RTLD_NEXT, "IONotificationPortDestroy"));
  destroy(port);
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
    manager.devices_.emplace(id, std::move(device));
  }

  static void notify_matched(iokit_hid_manager& manager, iokit_registry_entry_id::value_t id) {
    if (auto it = manager.devices_.find(id); it != manager.devices_.end()) {
      manager.notify_device_matched(id, *it->second);
    }
  }

  static void schedule_matched(iokit_hid_manager& manager, iokit_registry_entry_id::value_t id) {
    auto [it, inserted] = manager.devices_.emplace(id, std::make_shared<iokit_hid_manager::device_state>());
    manager.schedule_device_matched(id, it->second);
  }

  static void service_matched(iokit_hid_manager& manager, iokit_registry_entry_id::value_t id, size_t monitor_index = 0) {
    manager.service_matched(monitor_index, id, {});
  }

  static void notify_terminated(iokit_hid_manager& manager, iokit_registry_entry_id::value_t id, size_t monitor_index = 0) {
    manager.service_terminated(monitor_index, id);
  }

  static CFDictionaryRef matching_dictionary(const iokit_hid_manager& manager) {
    return *manager.matching_dictionaries_.front();
  }

  static void notify_error(iokit_hid_manager& manager, const std::string& message, kern_return result) {
    manager.notify_error(message, result);
  }

  static bool match_recorded(const iokit_hid_manager& manager, iokit_registry_entry_id::value_t id) {
    auto it = manager.devices_.find(id);
    return it != manager.devices_.end() && it->second->matched;
  }
};
} // namespace pqrs::osx

int main() {
  using namespace boost::ut;
  using namespace boost::ut::literals;

  static_assert(!std::is_convertible_v<pqrs::osx::iokit_hid_manager*, pqrs::dispatcher::extra::dispatcher_client*>);

  "matching dictionaries are validated and copied at construction"_test = [] {
    using namespace pqrs::osx;
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>();

    auto dictionary = pqrs::cf::adopt_cf_ptr(IOServiceMatching("pqrs_iokit_hid_manager_test"));
    pqrs::cf::cf_ptr<CFDictionaryRef> matching(*dictionary);
    {
      iokit_hid_manager manager(dispatcher, run_loop_thread, {nullptr, matching});
      auto invalid_value = pqrs::cf::adopt_cf_ptr(CFSetCreate(kCFAllocatorDefault, nullptr, 0, &kCFTypeSetCallBacks));
      CFDictionarySetValue(*dictionary, CFSTR("invalid value"), *invalid_value);

      const auto snapshot = iokit_hid_manager_test_access::matching_dictionary(manager);
      expect(!CFDictionaryContainsKey(snapshot, CFSTR("invalid value")));
      expect(throws<std::invalid_argument>([&] {
        iokit_hid_manager invalid(dispatcher, run_loop_thread, {matching});
      }));

      manager.async_start();
      stop_and_wait(manager);
    }
    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "discarding a queued stop lets its captures call the dispatcher"_test = [] {
    using namespace std::chrono_literals;
    struct enqueue_on_destruction final {
      pqrs::dispatcher::dispatcher& dispatcher;
      const pqrs::dispatcher::object_id& object_id;
      std::promise<void>& work_ran;

      ~enqueue_on_destruction() {
        dispatcher.enqueue(object_id, [promise = &work_ran] {
          promise->set_value();
        });
      }
    };

    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>();
    auto manager = std::make_unique<pqrs::osx::iokit_hid_manager>(
        dispatcher, run_loop_thread, std::vector<pqrs::cf::cf_ptr<CFDictionaryRef>>{});
    auto object_id = pqrs::dispatcher::make_new_object_id();
    dispatcher->attach(object_id);

    std::promise<void> entered;
    std::promise<void> proceed;
    std::promise<void> destroyed;
    auto may_proceed = proceed.get_future();
    dispatcher->enqueue(object_id, [&] {
      entered.set_value();
      may_proceed.wait();
      manager.reset();
      destroyed.set_value();
    });
    entered.get_future().wait();

    std::promise<void> work_ran;
    bool completed = false;
    auto capture = std::make_shared<enqueue_on_destruction>(*dispatcher, object_id, work_ran);
    const auto accepted = manager->async_stop([capture = std::move(capture), &completed] {
      completed = true;
    });
    proceed.set_value();

    expect(accepted);
    if (!expect(destroyed.get_future().wait_for(5s) == std::future_status::ready) ||
        !expect(work_ran.get_future().wait_for(5s) == std::future_status::ready)) {
      std::abort();
    }
    expect(!completed);

    dispatcher->detach(object_id);
    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "a rejected stop request reports that there will be no completion"_test = [] {
    auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>();
    {
      auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
      auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
      pqrs::osx::iokit_hid_manager manager(dispatcher, run_loop_thread, {});
      dispatcher->terminate();

      bool completed = false;
      const pqrs::osx::iokit_hid_manager::stop_completion_handler completion = [&] {
        completed = true;
      };
      expect(!manager.async_stop(completion));
      expect(!manager.async_stop([&] {
        completed = true;
      }));
      expect(!completed);
    }
    run_loop_thread->terminate();
  };

  "a device stays matched until the last monitor reports termination"_test = [] {
    using namespace pqrs::osx;
    using namespace std::chrono_literals;
    auto time_source = std::make_shared<pqrs::dispatcher::pseudo_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>();

    {
      iokit_hid_manager manager(dispatcher, run_loop_thread, {}, 1s);
      using test_access = iokit_hid_manager_test_access;
      const auto id = iokit_registry_entry_id::value_t(1);
      size_t matches = 0;
      size_t terminations = 0;
      auto subscription = manager.connect({
          .device_matched = [&](auto, const auto&) {
            ++matches;
          },
          .device_terminated = [&](auto) {
            ++terminations;
          },
      });

      auto object_id = pqrs::dispatcher::make_new_object_id();
      dispatcher->attach(object_id);
      dispatcher->detach(object_id, [&] {
        device_attempts = 1; // The IOKit test double succeeds immediately.
        test_access::service_matched(manager, id, 0);
        test_access::service_matched(manager, id, 1);
        test_access::service_matched(manager, id, 1);
      });

      dispatcher->attach(object_id);
      const auto match_time = pqrs::dispatcher::time_point(1s);
      auto matched = pqrs::make_thread_wait();
      dispatcher->enqueue(object_id, [matched] {
        matched->notify();
      },
                          match_time);
      time_source->set_now(match_time);
      dispatcher->invoke();
      matched->wait_notice();
      expect(eq(matches, size_t{1}));

      dispatcher->detach(object_id, [&] {
        test_access::notify_terminated(manager, id, 0);
        test_access::notify_terminated(manager, id, 0);
      });
      expect(eq(terminations, size_t{0}));

      dispatcher->attach(object_id);
      dispatcher->detach(object_id, [&] {
        test_access::notify_terminated(manager, id, 1);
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
    size_t error_only_count = 0;
    bool error_payload_received = false;

    {
      iokit_hid_manager manager(dispatcher, run_loop_thread, {});
      const iokit_hid_manager::handlers callbacks{
          .device_matched = [&](auto id, const auto&) {
            ++match_count;
            match_recorded_during_callback = id == announced_id && test_access::match_recorded(manager, id);
          },
          .device_terminated = [&](auto id) {
            ++termination_count;
            match_cleared_during_callback = id == announced_id && !test_access::match_recorded(manager, id);
          },
          .error_occurred = [&](const auto& message, auto result) {
            ++error_count;
            error_payload_received = message == "test error" && result.get() == kIOReturnError && dispatcher->dispatcher_thread();
          },
      };
      auto subscription = manager.connect(callbacks);
      auto error_only = manager.connect({
          .error_occurred = [&](const auto&, auto) {
            ++error_only_count;
          },
      });
      expect(subscription.connected());
      expect(error_only.connected());
      expect(!manager.connect({}).connected());

      auto object_id = pqrs::dispatcher::make_new_object_id();
      dispatcher->attach(object_id);
      // Run the synthetic notifications on the dispatcher and wait for them to finish.
      dispatcher->detach(object_id, [&] {
        test_access::add_device(manager, announced_id);
        test_access::notify_matched(manager, announced_id);
        test_access::notify_terminated(manager, announced_id);
        test_access::notify_terminated(manager, announced_id);

        test_access::add_device(manager, unannounced_id);
        test_access::notify_terminated(manager, unannounced_id);
        test_access::notify_matched(manager, unannounced_id);
        test_access::notify_error(manager, "test error", kIOReturnError);
      });

      subscription.reset();
      dispatcher->attach(object_id);
      dispatcher->detach(object_id, [&] {
        test_access::add_device(manager, announced_id);
        test_access::notify_matched(manager, announced_id);
        test_access::notify_terminated(manager, announced_id);
        test_access::notify_error(manager, "test error", kIOReturnError);
      });
    }

    expect(match_recorded_during_callback);
    expect(match_cleared_during_callback);
    expect(eq(match_count, size_t{1}));
    expect(eq(termination_count, size_t{1}));
    expect(eq(error_count, size_t{1}));
    expect(eq(error_only_count, size_t{2}));
    expect(error_payload_received);

    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "destroying the manager during a notification skips later subscriptions"_test = [] {
    using namespace pqrs::osx;
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>();
    auto manager = std::make_unique<iokit_hid_manager>(dispatcher, run_loop_thread,
                                                       std::vector<pqrs::cf::cf_ptr<CFDictionaryRef>>{});
    auto destroy_manager = manager->connect({
        .error_occurred = [&](const auto&, auto) {
          manager.reset();
        },
    });
    bool later_subscription_called = false;
    auto later_subscription = manager->connect({
        .error_occurred = [&](const auto&, auto) {
          later_subscription_called = true;
        },
    });

    auto object_id = pqrs::dispatcher::make_new_object_id();
    dispatcher->attach(object_id);
    dispatcher->detach(object_id, [&] {
      iokit_hid_manager_test_access::notify_error(*manager, "test error", kIOReturnError);
    });

    expect(!manager);
    expect(!later_subscription_called);
    expect(!destroy_manager.connected());
    expect(!later_subscription.connected());

    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "notifications reach later subscriptions before rethrowing the first exception"_test = [] {
    using namespace pqrs::osx;
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>();
    {
      iokit_hid_manager manager(dispatcher, run_loop_thread, {});
      auto first = manager.connect({
          .error_occurred = [](const auto&, auto) {
            throw std::runtime_error("first");
          },
      });
      size_t later_calls = 0;
      auto second = manager.connect({
          .error_occurred = [&](const auto&, auto) {
            ++later_calls;
            throw std::logic_error("second");
          },
      });
      auto last = manager.connect({
          .error_occurred = [&](const auto&, auto) {
            ++later_calls;
          },
      });

      bool caught_first = false;
      auto object_id = pqrs::dispatcher::make_new_object_id();
      dispatcher->attach(object_id);
      dispatcher->detach(object_id, [&] {
        try {
          iokit_hid_manager_test_access::notify_error(manager, "test error", kIOReturnError);
        } catch (const std::runtime_error& e) {
          caught_first = std::string_view(e.what()) == "first";
        } catch (...) {
        }
      });

      expect(caught_first);
      expect(eq(later_calls, size_t{2}));
    }
    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "a delayed match from before stop is discarded when the same device is found after restart"_test = [] {
    using namespace pqrs::osx;
    using namespace std::chrono_literals;
    auto time_source = std::make_shared<pqrs::dispatcher::pseudo_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>();
    {
      iokit_hid_manager manager(dispatcher, run_loop_thread, {}, 10s);
      std::vector<pqrs::dispatcher::time_point> match_times;
      auto subscription = manager.connect({
          .device_matched = [&](auto, const auto&) {
            match_times.push_back(time_source->now());
          },
      });
      const auto id = iokit_registry_entry_id::value_t(1);
      auto object_id = pqrs::dispatcher::make_new_object_id();
      dispatcher->attach(object_id);

      // The barrier runs after all tasks already queued for this time.
      auto run_at = [&](pqrs::dispatcher::time_point when, auto function) {
        auto done = pqrs::make_thread_wait();
        dispatcher->enqueue(object_id, [&, done] {
          function();
          done->notify();
        },
                            when);
        time_source->set_now(when);
        dispatcher->invoke();
        done->wait_notice();
      };

      manager.async_start();
      run_at(pqrs::dispatcher::time_point(1s), [&] {
        iokit_hid_manager_test_access::schedule_matched(manager, id);
      });
      stop_and_wait(manager);
      manager.async_start();
      run_at(pqrs::dispatcher::time_point(3s), [&] {
        iokit_hid_manager_test_access::schedule_matched(manager, id);
      });

      run_at(pqrs::dispatcher::time_point(11s), [] {});
      expect(match_times.empty());
      const auto new_match_time = pqrs::dispatcher::time_point(13s);
      run_at(new_match_time, [] {});
      expect(match_times == std::vector{new_match_time});

      dispatcher->detach(object_id);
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
      pqrs::osx::iokit_hid_manager manager(dispatcher, run_loop_thread, {matching, matching});
      std::promise<void> retry_observed;
      auto retry = retry_observed.get_future();
      port_attempts = 0;
      port_retry_observed.store(&retry_observed);
      size_t error_count = 0;
      auto subscription = manager.connect({
          .error_occurred = [&](const auto& message, auto) {
            if (message.find("IONotificationPortCreate") != std::string::npos) {
              ++error_count;
            }
          },
      });
      manager.async_start();
      const auto retry_status = retry.wait_for(5s);
      stop_and_wait(manager);
      port_retry_observed.store(nullptr);

      expect(retry_status == std::future_status::ready);
      expect(eq(port_attempts.load(), 3u));
      expect(eq(error_count, size_t{1}));
    }

    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "stopping cancels a pending monitor start retry"_test = [] {
    using namespace std::chrono_literals;
    auto time_source = std::make_shared<pqrs::dispatcher::pseudo_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>();
    const auto matching = pqrs::cf::adopt_cf_ptr(static_cast<CFDictionaryRef>(IOServiceMatching("pqrs_iokit_hid_manager_test")));

    {
      pqrs::osx::iokit_hid_manager manager(dispatcher, run_loop_thread, {matching});
      std::promise<void> unexpected_retry;
      port_attempts = 0;
      port_retry_observed.store(&unexpected_retry);
      auto failed = pqrs::make_thread_wait();
      auto subscription = manager.connect({
          .error_occurred = [failed](const auto&, auto) {
            failed->notify();
          },
      });
      manager.async_start();
      failed->wait_notice();

      // Wait until the run loop posted the failed start result and the
      // dispatcher had a chance to schedule its retry.
      auto loop_barrier = pqrs::make_thread_wait();
      run_loop_thread->enqueue(^{ loop_barrier->notify(); });
      loop_barrier->wait_notice();
      auto object_id = pqrs::dispatcher::make_new_object_id();
      dispatcher->attach(object_id);
      auto dispatcher_barrier = pqrs::make_thread_wait();
      dispatcher->enqueue(object_id, [dispatcher_barrier] {
        dispatcher_barrier->notify();
      });
      dispatcher_barrier->wait_notice();

      stop_and_wait(manager);

      const auto after_retry = pqrs::dispatcher::time_point(2s);
      time_source->set_now(after_retry);
      auto checked = pqrs::make_thread_wait();
      dispatcher->enqueue(object_id, [checked] {
        checked->notify();
      },
                          after_retry);
      checked->wait_notice();
      auto loop_checked = pqrs::make_thread_wait();
      run_loop_thread->enqueue(^{ loop_checked->notify(); });
      loop_checked->wait_notice();
      port_retry_observed.store(nullptr);

      expect(eq(port_attempts.load(), 1u));
      dispatcher->detach(object_id);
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
      iokit_hid_manager manager(dispatcher, run_loop_thread, {}, 100ms);
      const auto id = iokit_registry_entry_id::value_t(1);
      size_t matches = 0;
      size_t errors = 0;
      auto subscription = manager.connect({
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
      });
      auto object_id = pqrs::dispatcher::make_new_object_id();
      dispatcher->attach(object_id);
      auto run_at = [&](auto when, auto function) {
        auto done = pqrs::make_thread_wait();
        dispatcher->enqueue(object_id, [&, done] {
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
        iokit_hid_manager_test_access::service_matched(manager, id);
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
        iokit_hid_manager_test_access::service_matched(manager, disconnected_id);
        iokit_hid_manager_test_access::notify_terminated(manager, disconnected_id);
      });
      run_at(time_point(4s), [] {});
      expect(eq(device_attempts, 1u));
      dispatcher->detach(object_id);
    }

    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "stop completions wait for service monitor shutdown"_test = [] {
    using namespace std::chrono_literals;
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>();
    const auto matching = pqrs::cf::adopt_cf_ptr(static_cast<CFDictionaryRef>(IOServiceMatching("pqrs_iokit_hid_manager_test")));

    {
      pqrs::osx::iokit_hid_manager manager(dispatcher, run_loop_thread, {matching, matching});
      auto entered = std::make_shared<std::promise<void>>();
      std::promise<void> resume;
      auto gate = resume.get_future().share();
      run_loop_thread->enqueue(^{
        entered->set_value();
        gate.wait();
      });
      entered->get_future().wait();

      manager.async_start();
      std::promise<bool> first;
      std::promise<bool> second;
      auto first_completion = first.get_future();
      auto second_completion = second.get_future();
      if (!manager.async_stop([&] {
            first.set_value(dispatcher->dispatcher_thread());
          }) ||
          !manager.async_stop([&] {
            second.set_value(dispatcher->dispatcher_thread());
          })) {
        std::abort();
      }

      auto object_id = pqrs::dispatcher::make_new_object_id();
      dispatcher->attach(object_id);
      std::promise<void> processed;
      dispatcher->enqueue(object_id, [&] {
        processed.set_value();
      });
      processed.get_future().wait();

      const auto first_before_resume = first_completion.wait_for(0s);
      const auto second_before_resume = second_completion.wait_for(0s);
      resume.set_value();
      expect(first_before_resume == std::future_status::timeout);
      expect(second_before_resume == std::future_status::timeout);
      if (!expect(first_completion.wait_for(5s) == std::future_status::ready) ||
          !expect(second_completion.wait_for(5s) == std::future_status::ready)) {
        std::abort();
      }
      expect(first_completion.get());
      expect(second_completion.get());
      dispatcher->detach(object_id);
    }

    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "a stop completes before cleanup of monitors started afterward"_test = [] {
    using namespace std::chrono_literals;
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>();
    const auto matching = pqrs::cf::adopt_cf_ptr(static_cast<CFDictionaryRef>(IOServiceMatching("pqrs_iokit_hid_manager_test")));

    {
      pqrs::osx::iokit_hid_manager manager(dispatcher, run_loop_thread, {matching});
      port_shutdown_gate gate;
      paused_port_shutdown.store(&gate);
      auto object_id = pqrs::dispatcher::make_new_object_id();
      dispatcher->attach(object_id);

      auto loop_paused = pqrs::make_thread_wait();
      auto release_loop = pqrs::make_thread_wait();
      manager.async_start();
      dispatcher->enqueue(object_id, [&] {
        run_loop_thread->enqueue(^{
          loop_paused->notify();
          release_loop->wait_notice();
        });
      });
      if (!loop_paused->wait_notice_for(5s)) {
        std::abort();
      }

      auto first_stopped = pqrs::make_thread_wait();
      auto second_stopped = pqrs::make_thread_wait();
      if (!manager.async_stop([first_stopped] {
            first_stopped->notify();
          })) {
        std::abort();
      }
      manager.async_start();
      dispatcher->enqueue(object_id, [&] {
        // Queue the second stop before the first can finish, but hold its
        // dispatcher task until the restarted monitor has registered.
        if (!manager.async_stop([second_stopped] {
              second_stopped->notify();
            })) {
          std::abort();
        }
        auto restarted = pqrs::make_thread_wait();
        run_loop_thread->enqueue(^{ restarted->notify(); });
        release_loop->notify();
        if (!restarted->wait_notice_for(5s)) {
          std::abort();
        }
      });

      if (!gate.entered->wait_notice_for(5s)) {
        std::abort();
      }
      const auto first_completed_while_second_blocked = first_stopped->wait_notice_for(2s);
      const auto second_completed_while_blocked = second_stopped->wait_notice_for(0s);
      gate.resume->notify();

      expect(first_completed_while_second_blocked);
      expect(!second_completed_while_blocked);
      if (!expect(first_stopped->wait_notice_for(5s)) || !expect(second_stopped->wait_notice_for(5s))) {
        std::abort();
      }
      paused_port_shutdown.store(nullptr);
      dispatcher->detach(object_id);
    }

    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "iokit_hid_manager stress testing"_test = [] {
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>();

    auto object_id = pqrs::dispatcher::make_new_object_id();
    dispatcher->attach(object_id);

    for (int i = 0; i < 10000; ++i) {
      if (i % 100 == 0) {
        std::cout << "." << std::flush;
      }

      std::vector<pqrs::cf::cf_ptr<CFDictionaryRef>> matching_dictionaries;

      auto matching_dictionary = pqrs::cf::adopt_cf_ptr(static_cast<CFDictionaryRef>(IOServiceMatching(kIOHIDDeviceKey)));
      expect(matching_dictionary);
      matching_dictionaries.emplace_back(matching_dictionary);

      auto hid_manager = std::make_unique<pqrs::osx::iokit_hid_manager>(dispatcher,
                                                                        run_loop_thread,
                                                                        matching_dictionaries);

      auto subscription = hid_manager->connect({
          .device_matched = [](auto, const auto&) {},
          .device_terminated = [](auto) {},
      });

      hid_manager->async_start();

      // wait until iokit_hid_manager is started.
      {
        auto wait = pqrs::make_thread_wait();

        dispatcher->enqueue(
            object_id,
            [wait] {
              wait->notify();
            });

        wait->wait_notice();
      }

      stop_and_wait(*hid_manager);
      hid_manager = nullptr;
    }

    std::cout << std::endl;

    dispatcher->detach(object_id);

    run_loop_thread->terminate();
    run_loop_thread = nullptr;

    dispatcher->terminate();
    dispatcher = nullptr;
  };

  return 0;
}
