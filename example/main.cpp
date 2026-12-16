#include <IOKit/hid/IOHIDUsageTables.h>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <pqrs/osx/autorelease_pool.hpp>
#include <pqrs/osx/iokit_hid_device.hpp>
#include <pqrs/osx/iokit_hid_manager.hpp>
#include <pthread.h>
#include <utility>

int main() {
  // The worker threads inherit this mask. The main thread handles SIGINT
  // synchronously so shutdown can use locks and condition variables.
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGINT);
  if (const auto error = pthread_sigmask(SIG_BLOCK, &signals, nullptr); error != 0) {
    std::cerr << "pthread_sigmask failed: " << std::strerror(error) << std::endl;
    return EXIT_FAILURE;
  }

  auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
  auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source,
                                                                   pqrs::osx::autorelease_pool::execute_with_autorelease_pool);
  auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>(pqrs::cf::run_loop_thread::failure_policy::abort,
                                                                     pqrs::osx::autorelease_pool::execute_with_autorelease_pool);

  std::vector<pqrs::cf::cf_ptr<CFDictionaryRef>> matching_dictionaries{
      pqrs::osx::iokit_hid_manager::make_matching_dictionary(
          pqrs::hid::usage_page::generic_desktop,
          pqrs::hid::usage::generic_desktop::keyboard),

      pqrs::osx::iokit_hid_manager::make_matching_dictionary(
          pqrs::hid::usage_page::generic_desktop,
          pqrs::hid::usage::generic_desktop::mouse),

      pqrs::osx::iokit_hid_manager::make_matching_dictionary(
          pqrs::hid::usage_page::generic_desktop,
          pqrs::hid::usage::generic_desktop::pointer),

      pqrs::osx::iokit_hid_manager::make_matching_dictionary(
          pqrs::hid::usage_page::apple_vendor),
  };

  pqrs::osx::iokit_hid_manager::handlers callbacks{
      .device_matched = [](auto registry_entry_id, const auto& device_ptr) {
        std::cout << "device_matched registry_entry_id:" << registry_entry_id << std::endl;

        if (device_ptr) {
          pqrs::osx::iokit_hid_device d(*device_ptr);

          if (auto manufacturer = d.find_manufacturer()) {
            std::cout << "  manufacturer: " << *manufacturer << std::endl;
          }

          if (auto product = d.find_product()) {
            std::cout << "  product: " << *product << std::endl;
          }
        }
      },
      .device_terminated = [](auto registry_entry_id) {
        std::cout << "device_terminated registry_entry_id:" << registry_entry_id << std::endl;
      },
      .error_occurred = [](const auto& message, auto result) {
        std::cerr << "error_occurred " << message << " " << result << std::endl;
      },
  };

  auto hid_manager = pqrs::osx::iokit_hid_manager::make(dispatcher,
                                                        run_loop_thread,
                                                        matching_dictionaries,
                                                        std::move(callbacks),
                                                        std::chrono::milliseconds(1000));

  if (!hid_manager) {
    std::cerr << "Failed to create the HID manager." << std::endl;
    run_loop_thread->terminate();
    dispatcher->terminate();
    return EXIT_FAILURE;
  }

  if (!hid_manager->async_start()) {
    std::cerr << "Failed to submit the HID manager start request." << std::endl;
    hid_manager = nullptr;
    run_loop_thread->terminate();
    dispatcher->terminate();
    return EXIT_FAILURE;
  }

  // hid_manager->async_set_device_matched_delay(std::chrono::milliseconds(5000));

  // ============================================================

  int received_signal = 0;
  const auto wait_error = sigwait(&signals, &received_signal);
  if (wait_error != 0) {
    std::cerr << "sigwait failed: " << std::strerror(wait_error) << std::endl;
  }

  // ============================================================

  hid_manager = nullptr;

  run_loop_thread->terminate();
  run_loop_thread = nullptr;

  dispatcher->terminate();
  dispatcher = nullptr;

  std::cout << "finished" << std::endl;

  return wait_error == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
