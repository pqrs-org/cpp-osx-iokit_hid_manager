#include <boost/ut.hpp>
#include <pqrs/osx/iokit_hid_manager.hpp>

namespace pqrs::osx {
struct iokit_hid_manager_test_access final {
  static void add_device(iokit_hid_manager& manager, iokit_registry_entry_id::value_t id) {
    manager.devices_.emplace(id, nullptr);
  }

  static void notify_matched(iokit_hid_manager& manager, iokit_registry_entry_id::value_t id) {
    manager.notify_device_matched(id, nullptr);
  }

  static void notify_terminated(iokit_hid_manager& manager, iokit_registry_entry_id::value_t id) {
    manager.notify_device_terminated(id);
  }

  static bool match_recorded(const iokit_hid_manager& manager, iokit_registry_entry_id::value_t id) {
    return manager.device_matched_called_ids_.contains(id);
  }
};
} // namespace pqrs::osx

int main() {
  using namespace boost::ut;
  using namespace boost::ut::literals;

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

    {
      iokit_hid_manager manager(dispatcher, run_loop_thread, {});
      manager.device_matched.connect([&](auto id, const auto&) {
        ++match_count;
        match_recorded_during_callback = id == announced_id && test_access::match_recorded(manager, id);
      });
      manager.device_terminated.connect([&](auto id) {
        ++termination_count;
        match_cleared_during_callback = id == announced_id && !test_access::match_recorded(manager, id);
      });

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
      });
    }

    expect(match_recorded_during_callback);
    expect(match_cleared_during_callback);
    expect(eq(match_count, size_t{1}));
    expect(eq(termination_count, size_t{1}));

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

      hid_manager->device_matched.connect([](auto&& registry_entry_id, auto&& device_ptr) {
        // std::cout << "device_matched registry_entry_id:" << registry_entry_id << std::endl;
      });

      hid_manager->device_terminated.connect([](auto&& registry_entry_id) {
        // std::cout << "device_terminated registry_entry_id:" << registry_entry_id << std::endl;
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

      hid_manager = nullptr;

      // wait until iokit_hid_manager is stopped.
      {
        auto wait = pqrs::make_thread_wait();

        dispatcher->enqueue(
            object_id,
            [wait] {
              wait->notify();
            });

        wait->wait_notice();
      }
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
