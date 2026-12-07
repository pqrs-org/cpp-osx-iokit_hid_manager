#pragma once

// pqrs::osx::iokit_hid_manager v6.3.0

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

// `pqrs::osx::iokit_hid_manager` can be used safely in a multi-threaded environment.

#include <IOKit/hid/IOHIDDevice.h>
#include <atomic>
#include <exception>
#include <functional>
#include <pqrs/cf/number.hpp>
#include <pqrs/gsl.hpp>
#include <pqrs/hid.hpp>
#include <pqrs/osx/iokit_service_monitor.hpp>
#include <pqrs/signal_slot/signal.hpp>
#include <unordered_map>
#include <variant>
#include <vector>

namespace pqrs::osx {
class iokit_hid_manager final : public dispatcher::extra::dispatcher_client {
private:
  // Keep the guard first so member initialization failures also detach.
  pqrs::dispatcher::extra::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_exception_guard_{*this};

public:
  struct handlers final {
    std::function<void(iokit_registry_entry_id::value_t, cf::cf_ptr<IOHIDDeviceRef>)> device_matched{};
    std::function<void(iokit_registry_entry_id::value_t)> device_terminated{};
    std::function<void(const std::string&, kern_return)> error_occurred{};
  };

  // Omitted handlers are ignored. Keep the returned handle for the whole
  // subscription, and reset or destroy it outside its callbacks.
  // Handlers run on the dispatcher. Lvalues are copied and rvalues are transferred.
  // If a handler throws, delivery continues and the first exception is rethrown.
  [[nodiscard]] signal_slot::scoped_connection connect(const handlers& callbacks) {
    auto weak = pqrs::make_weak(notifications_);
    return connect(weak, handlers(callbacks));
  }

  [[nodiscard]] signal_slot::scoped_connection connect(handlers&& callbacks) {
    return connect(pqrs::make_weak(notifications_), std::move(callbacks));
  }

  // Methods

  iokit_hid_manager(const iokit_hid_manager&) = delete;

  iokit_hid_manager(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
                    pqrs::not_null_shared_ptr_t<cf::run_loop_thread> run_loop_thread,
                    const std::vector<cf::cf_ptr<CFDictionaryRef>>& matching_dictionaries,
                    pqrs::dispatcher::duration device_matched_delay = pqrs::dispatcher::duration(0))
      : dispatcher_client(weak_dispatcher),
        run_loop_thread_(run_loop_thread),
        matching_dictionaries_(matching_dictionaries),
        device_matched_delay_(device_matched_delay) {
    dispatcher_client_constructor_exception_guard_.initialize();
  }

  // Complete async_stop before terminating either worker. Destruction stops
  // delivery and lets the service monitors schedule their native cleanup.
  ~iokit_hid_manager() override {
    notifications_->active.store(false);
    detach_from_dispatcher([this] {
      for (auto& service : service_monitors_) {
        // Destruction can happen in a forwarded service notification. The
        // monitor disconnects the slot without waiting for its own callback.
        static_cast<void>(service->subscription.release());
      }
      service_monitors_.clear();
    });
  }

  // A monitor that fails to start retries automatically until it starts or is stopped.
  void async_start() {
    enqueue_to_dispatcher([this] {
      start();
    });
  }

  using stop_completion_handler = std::function<void()>;

  // Completion runs on the dispatcher after the service monitors finish
  // native cleanup. Keep the manager and both workers alive until it runs.
  void async_stop(const stop_completion_handler& completion) {
    async_stop(stop_completion_handler(completion));
  }

  void async_stop(stop_completion_handler&& completion = {}) {
    std::shared_ptr<stop_completion_handler> stored;
    if (completion) {
      stored = std::make_shared<stop_completion_handler>();
      stored->swap(completion);
    }
    enqueue_to_dispatcher([this, stored = std::move(stored)] {
      stop(stored);
    });
  }

  void async_set_device_matched_delay(pqrs::dispatcher::duration value) {
    enqueue_to_dispatcher([this, value] {
      device_matched_delay_ = value;
    });
  }

  [[nodiscard]] static cf::cf_ptr<CFDictionaryRef> make_matching_dictionary(hid::usage_page::value_t hid_usage_page,
                                                                            hid::usage::value_t hid_usage) {
    if (auto matching_dictionary = IOServiceMatching(kIOHIDDeviceKey)) {
      if (auto number = cf::make_cf_number(type_safe::get(hid_usage_page))) {
        CFDictionarySetValue(matching_dictionary,
                             CFSTR(kIOHIDDeviceUsagePageKey),
                             *number);
      }
      if (auto number = cf::make_cf_number(type_safe::get(hid_usage))) {
        CFDictionarySetValue(matching_dictionary,
                             CFSTR(kIOHIDDeviceUsageKey),
                             *number);
      }

      return cf::adopt_cf_ptr(static_cast<CFDictionaryRef>(matching_dictionary));
    }

    return nullptr;
  }

  [[nodiscard]] static cf::cf_ptr<CFDictionaryRef> make_matching_dictionary(hid::usage_page::value_t hid_usage_page) {
    if (auto matching_dictionary = IOServiceMatching(kIOHIDDeviceKey)) {
      if (auto number = cf::make_cf_number(type_safe::get(hid_usage_page))) {
        CFDictionarySetValue(matching_dictionary,
                             CFSTR(kIOHIDDeviceUsagePageKey),
                             *number);
      }

      return cf::adopt_cf_ptr(static_cast<CFDictionaryRef>(matching_dictionary));
    }

    return nullptr;
  }

private:
  friend struct iokit_hid_manager_test_access;

  // Notifications are delivered synchronously, so payloads can borrow arguments.
  struct matched_event final {
    iokit_registry_entry_id::value_t id;
    const cf::cf_ptr<IOHIDDeviceRef>& device;

    void deliver(const handlers& callbacks) const {
      if (callbacks.device_matched) {
        callbacks.device_matched(id, device);
      }
    }
  };

  struct terminated_event final {
    iokit_registry_entry_id::value_t id;

    void deliver(const handlers& callbacks) const {
      if (callbacks.device_terminated) {
        callbacks.device_terminated(id);
      }
    }
  };

  struct error_event final {
    const std::string& message;
    kern_return result;

    void deliver(const handlers& callbacks) const {
      if (callbacks.error_occurred) {
        callbacks.error_occurred(message, result);
      }
    }
  };

  using notification = std::variant<matched_event, terminated_event, error_event>;

  struct notification_state final {
    signal_slot::signal<void(const notification&, std::exception_ptr&)> signal;
    std::atomic<bool> active{true};
  };

  static signal_slot::scoped_connection connect(const std::weak_ptr<notification_state>& weak,
                                                handlers&& callbacks) {
    if (!callbacks.device_matched && !callbacks.device_terminated && !callbacks.error_occurred) {
      return {};
    }

    auto stored = std::make_shared<handlers>();
    stored->device_matched.swap(callbacks.device_matched);
    stored->device_terminated.swap(callbacks.device_terminated);
    stored->error_occurred.swap(callbacks.error_occurred);

    if (auto state = weak.lock(); state && state->active.load()) {
      return state->signal.connect([weak, stored = std::move(stored)](const notification& event, std::exception_ptr& first_error) {
        if (auto state = weak.lock(); state && state->active.load()) {
          try {
            std::visit([&](const auto& payload) { payload.deliver(*stored); }, event);
          } catch (...) {
            if (!first_error) {
              first_error = std::current_exception();
            }
          }
        }
      });
    }

    return {};
  }

  void deliver_notification(const notification& event) {
    std::exception_ptr first_error;
    notifications_->signal(event, first_error);
    if (first_error) {
      std::rethrow_exception(first_error);
    }
  }

  struct device_state final {
    cf::cf_ptr<IOHIDDeviceRef> device;
    iokit_object_ptr service{};
    bool matched{false};
  };

  struct service_subscription final : private dispatcher::extra::dispatcher_client,
                                      std::enable_shared_from_this<service_subscription> {
    service_subscription(const std::weak_ptr<dispatcher::dispatcher>& weak_dispatcher,
                         pqrs::not_null_shared_ptr_t<iokit_service_monitor> monitor,
                         signal_slot::scoped_connection&& subscription)
        : dispatcher_client(weak_dispatcher),
          monitor(std::move(monitor)),
          subscription(std::move(subscription)) {
    }

    ~service_subscription() override {
      detach_from_dispatcher();
    }

    void start() {
      if (!std::exchange(start_requested_, true)) {
        start_monitor();
      }
    }

    pqrs::not_null_shared_ptr_t<iokit_service_monitor> monitor;
    signal_slot::scoped_connection subscription;

  private:
    void start_monitor() {
      monitor->async_start([weak = weak_from_this()](auto result) {
        if (result.status == iokit_service_monitor::start_status::failed) {
          if (auto self = weak.lock()) {
            self->enqueue_to_dispatcher(
                [weak] {
                  if (auto self = weak.lock()) {
                    self->start_monitor();
                  }
                },
                self->when_now() + std::chrono::seconds(1));
          }
        }
      });
    }

    bool start_requested_{false};
  };

  struct stop_state final {
    std::unordered_map<const iokit_service_monitor*, pqrs::not_null_shared_ptr_t<iokit_service_monitor>> monitors;
    std::vector<pqrs::not_null_shared_ptr_t<stop_completion_handler>> completions;

    void complete_if_idle() {
      if (!monitors.empty()) {
        return;
      }

      std::exception_ptr first_error;
      for (const auto& completion : std::exchange(completions, {})) {
        try {
          (*completion)();
        } catch (...) {
          if (!first_error) {
            first_error = std::current_exception();
          }
        }
      }
      if (first_error) {
        std::rethrow_exception(first_error);
      }
    }
  };

  // This method is executed in the dispatcher thread.
  void start() {
    if (service_monitors_.empty()) {
      for (const auto& matching_dictionary : matching_dictionaries_) {
        if (matching_dictionary) {
          pqrs::not_null_shared_ptr_t<iokit_service_monitor> monitor = std::make_shared<iokit_service_monitor>(weak_dispatcher_,
                                                                                                               run_loop_thread_,
                                                                                                               *matching_dictionary);
          auto subscription = monitor->connect({
              .service_matched = [this](auto id, const auto& service) { service_matched(id, service); },
              .service_terminated = [this](auto id) { notify_device_terminated(id); },
              .error_occurred = [this](const auto& message, auto result) { notify_error(message, result); },
          });
          service_monitors_.emplace_back(std::make_shared<service_subscription>(weak_dispatcher_, std::move(monitor), std::move(subscription)));
        }
      }
    }

    for (const auto& service : service_monitors_) {
      service->start();
    }
  }

  void service_matched(iokit_registry_entry_id::value_t id,
                       const iokit_object_ptr& service) {
    if (devices_.contains(id)) {
      return;
    }

    pqrs::not_null_shared_ptr_t<device_state> device = std::make_shared<device_state>();
    device->service = service;
    devices_.emplace(id, device);
    create_device(id, device, true);
  }

  void create_device(iokit_registry_entry_id::value_t id,
                     const pqrs::not_null_shared_ptr_t<device_state>& device,
                     bool report_failure) {
    if (auto created = IOHIDDeviceCreate(kCFAllocatorDefault, *device->service)) {
      device->device = cf::adopt_cf_ptr(created);
      device->service.reset();
      schedule_device_matched(id, device);
      return;
    }

    // A missed creation must be retried here. The service monitor already
    // recorded this ID and will not report it again while it stays connected.
    enqueue_to_dispatcher(
        [this, id, weak = pqrs::make_weak(device)] {
          if (auto device = weak.lock()) {
            create_device(id, pqrs::not_null_shared_ptr_t<device_state>(std::move(device)), false);
          }
        },
        when_now() + std::chrono::seconds(1));

    if (report_failure) {
      notify_error("IOHIDDeviceCreate failed for registry entry " + std::to_string(type_safe::get(id)),
                   kIOReturnError);
    }
  }

  void schedule_device_matched(iokit_registry_entry_id::value_t id,
                               const pqrs::not_null_shared_ptr_t<device_state>& device) {
    enqueue_to_dispatcher(
        [this, id, weak = pqrs::make_weak(device)] {
          // Termination or stop removes this device even if the ID is reused.
          if (auto device = weak.lock()) {
            notify_device_matched(id, *device);
          }
        },
        when_now() + device_matched_delay_);
  }

  void notify_device_matched(iokit_registry_entry_id::value_t registry_entry_id,
                             device_state& device) {
    // Finish updating state before calling slots that can release this manager.
    device.matched = true;
    deliver_notification(matched_event{registry_entry_id, device.device});
  }

  void notify_device_terminated(iokit_registry_entry_id::value_t registry_entry_id) {
    if (auto it = devices_.find(registry_entry_id); it != devices_.end()) {
      const auto matched = it->second->matched;
      devices_.erase(it);
      if (matched) {
        deliver_notification(terminated_event{registry_entry_id});
      }
    }
  }

  void notify_error(const std::string& message, kern_return result) {
    deliver_notification(error_event{message, result});
  }

  // This method is executed in the dispatcher thread.
  void stop(const std::shared_ptr<stop_completion_handler>& completion) {
    auto stopping = stop_state_;
    if (completion) {
      stopping->completions.emplace_back(completion);
    }

    for (const auto& service : std::exchange(service_monitors_, {})) {
      auto id = &*service->monitor;
      stopping->monitors.emplace(id, service->monitor);
      service->monitor->async_shutdown([weak = pqrs::make_weak(stopping), id] {
        if (auto state = weak.lock()) {
          state->monitors.erase(id);
          state->complete_if_idle();
        }
      });
    }
    devices_.clear();
    stopping->complete_if_idle();
  }

  pqrs::not_null_shared_ptr_t<cf::run_loop_thread> run_loop_thread_;
  std::vector<cf::cf_ptr<CFDictionaryRef>> matching_dictionaries_;
  pqrs::dispatcher::duration device_matched_delay_;
  std::unordered_map<iokit_registry_entry_id::value_t, pqrs::not_null_shared_ptr_t<device_state>> devices_;
  const pqrs::not_null_shared_ptr_t<stop_state> stop_state_ = std::make_shared<stop_state>();
  std::vector<pqrs::not_null_shared_ptr_t<service_subscription>> service_monitors_;
  const pqrs::not_null_shared_ptr_t<notification_state> notifications_ = std::make_shared<notification_state>();
};
} // namespace pqrs::osx
