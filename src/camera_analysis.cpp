#include "camera_analysis_internal.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <limits>
#include <map>
#include <tuple>
#include <thread>
#include <utility>

namespace huxerui::camera::detail {
namespace {

constexpr unsigned cpu_bit = AnalysisAccessBit(AnalysisAccess::Cpu);
constexpr unsigned gpu_bit = AnalysisAccessBit(AnalysisAccess::Gpu);
constexpr std::size_t frame_budget = 4;

bool ValidRate(std::optional<double> rate) {
  return !rate || (std::isfinite(*rate) && *rate > 0);
}

bool Allows(const AnalysisTransfers& allowed, const AnalysisTransfers& actual) {
  return (!actual.cpu_copy || allowed.cpu_copy) && (!actual.gpu_copy || allowed.gpu_copy) &&
      (!actual.upload || allowed.upload) && (!actual.readback || allowed.readback) &&
      (!actual.conversion || allowed.conversion);
}

bool Allows(AnalysisRetention minimum, AnalysisRetention actual) {
  return minimum == AnalysisRetention::Scoped || actual == AnalysisRetention::Retainable;
}

bool Matches(const AnalysisRepresentationRequest& request, const AnalysisCandidate& candidate) {
  const auto& value = candidate.representation;
  return request.access == value.access && Allows(request.minimum_retention, value.retention) &&
      Allows(request.allowed_transfers, value.transfers) &&
      std::ranges::find(request.formats, value.format) != request.formats.end() &&
      (!value.gpu_interop || std::ranges::find(request.gpu_interop, *value.gpu_interop) != request.gpu_interop.end());
}

bool ValidConfig(const AnalysisConfig& config) {
  if (const auto* options = std::get_if<AnalysisOptions>(&config))
    return !options->preferred_inputs.empty();
  const auto& profiles = std::get<AdvancedAnalysisOptions>(config).preferred_profiles;
  if (profiles.empty()) return false;
  for (const auto& profile : profiles) {
    if (profile.outputs.empty()) return false;
    std::vector<AnalysisOutputId> ids;
    for (const auto& output : profile.outputs) {
      if (!output.id || std::ranges::find(ids, output.id) != ids.end() || output.representations.empty() ||
          (output.preferred_pixel_width == 0) != (output.preferred_pixel_height == 0) || !ValidRate(output.preferred_fps))
        return false;
      ids.push_back(output.id);
      unsigned accesses = 0;
      for (const auto& request : output.representations) {
        const auto access = AnalysisAccessBit(request.access);
        if ((accesses & access) || request.formats.empty() ||
            (request.access == AnalysisAccess::Cpu) != request.gpu_interop.empty()) return false;
        accesses |= access;
      }
    }
  }
  return true;
}

struct Binding {
  AnalysisOutputFormat output;
  std::vector<AnalysisCandidate> candidates;
};

Binding Bind(const AnalysisSource& source, std::optional<AnalysisOutputId> id, std::uint64_t generation,
             std::vector<AnalysisCandidate> candidates) {
  Binding binding{{id, generation, source.id, source.format, source.dispatch, {}}, std::move(candidates)};
  for (const auto& candidate : binding.candidates) binding.output.representations.push_back(candidate.representation);
  return binding;
}

std::pair<std::size_t, std::size_t> RepresentationRank(const AnalysisRepresentationRequest& request,
                                                       const AnalysisCandidate& candidate) {
  const auto format = std::ranges::find(request.formats, candidate.representation.format);
  auto interop = request.gpu_interop.begin();
  if (candidate.representation.gpu_interop)
    interop = std::ranges::find(request.gpu_interop, *candidate.representation.gpu_interop);
  return {static_cast<std::size_t>(format - request.formats.begin()),
          static_cast<std::size_t>(interop - request.gpu_interop.begin())};
}

std::optional<Binding> SelectOutput(const AnalysisOutputRequest& request, std::span<const AnalysisSource> sources,
                                   std::uint64_t generation) {
  using Rank = std::tuple<std::vector<std::size_t>, double, double>;
  std::optional<Rank> best_rank;
  std::optional<Binding> best;
  for (const auto& source : sources) {
    std::vector<AnalysisCandidate> selected;
    std::vector<std::size_t> preference;
    for (const auto& requested : request.representations) {
      const AnalysisCandidate* choice = nullptr;
      std::pair<std::size_t, std::size_t> best_preference;
      for (const auto& candidate : source.candidates) {
        if (!Matches(requested, candidate)) continue;
        const auto rank = RepresentationRank(requested, candidate);
        if (!choice || rank < best_preference) {
          choice = &candidate;
          best_preference = rank;
        }
      }
      if (!choice) break;
      selected.push_back(*choice);
      preference.push_back(best_preference.first);
      preference.push_back(best_preference.second);
    }
    if (selected.size() != request.representations.size()) continue;
    double size_distance = 0;
    if (request.preferred_pixel_width && source.format.pixel_width && source.format.pixel_height) {
      size_distance = std::abs(std::log(static_cast<double>(source.format.pixel_width) / request.preferred_pixel_width)) +
          std::abs(std::log(static_cast<double>(source.format.pixel_height) / request.preferred_pixel_height));
    }
    auto fps_distance = 0.0;
    if (request.preferred_fps) {
      const auto fps = source.format.frame_rate;
      fps_distance = fps ? std::abs(*request.preferred_fps - std::clamp(*request.preferred_fps, fps->min_fps, fps->max_fps))
                         : std::numeric_limits<double>::infinity();
    }
    Rank rank{std::move(preference), size_distance, fps_distance};
    if (!best || rank < *best_rank) {
      best_rank = std::move(rank);
      best = Bind(source, request.id, generation, std::move(selected));
    }
  }
  return best;
}

struct Selection {
  std::optional<std::size_t> profile;
  std::vector<Binding> bindings;
};

Selection Select(const AnalysisConfig& config, std::span<const AnalysisSource> sources, std::uint64_t generation) {
  if (const auto* options = std::get_if<AnalysisOptions>(&config)) {
    for (const auto input : options->preferred_inputs) {
      for (const auto& source : sources) {
        for (const auto& candidate : source.candidates) {
          if (candidate.input == input && Allows(options->minimum_retention, candidate.representation.retention))
            return {{}, {Bind(source, {}, generation, {candidate})}};
        }
      }
    }
    return {};
  }

  const auto& profiles = std::get<AdvancedAnalysisOptions>(config).preferred_profiles;
  for (std::size_t i = 0; i < profiles.size(); ++i) {
    Selection result{i, {}};
    for (const auto& request : profiles[i].outputs) {
      auto selected = SelectOutput(request, sources, generation);
      if (!selected) break;
      result.bindings.push_back(std::move(*selected));
    }
    if (result.bindings.size() == profiles[i].outputs.size()) return result;
  }
  return {};
}

std::vector<std::size_t> SelectionRank(const AnalysisConfig& config, const Selection& selection) {
  if (const auto* options = std::get_if<AnalysisOptions>(&config)) {
    const auto input = selection.bindings.front().candidates.front().input;
    return {static_cast<std::size_t>(std::ranges::find(options->preferred_inputs, *input) - options->preferred_inputs.begin())};
  }
  const auto& profile = std::get<AdvancedAnalysisOptions>(config).preferred_profiles[*selection.profile];
  std::vector<std::size_t> result{*selection.profile};
  for (std::size_t i = 0; i < profile.outputs.size(); ++i) {
    const auto& requested = profile.outputs[i].representations;
    const auto& selected = selection.bindings[i].candidates;
    for (std::size_t j = 0; j < requested.size(); ++j) {
      const auto [format, interop] = RepresentationRank(requested[j], selected[j]);
      result.push_back(format);
      result.push_back(interop);
    }
  }
  return result;
}

Task<void> WaitForSubscription(std::shared_ptr<AnalysisSubscriptionData> state);

} // namespace

struct AnalysisFrameSlot {
  std::weak_ptr<AnalysisSubscriptionData> subscriber;
  ~AnalysisFrameSlot();
};

struct AnalysisFrameUse final : std::enable_shared_from_this<AnalysisFrameUse> {
  explicit AnalysisFrameUse(std::shared_ptr<const AnalysisFrameData> frame)
      : data(std::move(frame)), gpu(this) {}

  std::shared_ptr<const AnalysisFrameUse> RetainRepresentations(unsigned representations) const {
    if (!data->scoped) return shared_from_this();
    // A retained representation can outlive a scoped borrow from the same sample.
    auto sample = std::make_shared<AnalysisFrameData>();
    sample->reservation = data->reservation;
    sample->info = data->info;
    sample->retainable = representations;
    if (representations & cpu_bit) sample->map_cpu = data->map_cpu;
    if (representations & gpu_bit) sample->gpu = data->gpu;
    auto retained = std::make_shared<AnalysisFrameUse>(std::move(sample));
    retained->slot = slot;
    retained->gpu_busy = gpu_busy;
    return retained;
  }

  std::shared_ptr<AnalysisFrameSlot> slot;
  std::shared_ptr<const AnalysisFrameData> data;
  AnalysisGpuFrame gpu;
  std::shared_ptr<std::atomic<bool>> gpu_busy;
};

struct AnalysisSubscriptionData final : std::enable_shared_from_this<AnalysisSubscriptionData> {
  AnalysisSubscriptionData(std::optional<AnalysisOutputId> output, AnalysisDelivery delivery, AnalysisFrameCallback callback)
      : output(output), requested(delivery), callback(std::move(callback)) {}

  void Update(AnalysisState state, const Binding* binding, const std::optional<AnalysisError>& error) {
    std::lock_guard lock(mutex);
    if (status.state == AnalysisSubscriptionState::Cancelling || status.state == AnalysisSubscriptionState::Closed ||
        status.state == AnalysisSubscriptionState::Failed) return;
    if (binding) {
      if (generation != binding->output.generation) {
        pending.clear();
        last_offer.reset();
      }
      generation = binding->output.generation;
      effective = requested;
      effective->max_in_flight = std::min(requested.max_in_flight, frame_budget);
      effective->pending_capacity = std::min(requested.pending_capacity, frame_budget - 1);
      inline_delivery = binding->output.dispatch != AnalysisDispatch::Worker ||
          std::ranges::any_of(binding->candidates, [](const auto& candidate) {
            return candidate.representation.retention == AnalysisRetention::Scoped && !candidate.queueable;
          });
      if (inline_delivery) effective->pending_capacity = 0;
      status = {AnalysisSubscriptionState::Running, {}};
    } else {
      pending.clear();
      last_offer.reset();
      effective.reset();
      generation = 0;
      if (state == AnalysisState::Running || state == AnalysisState::Unavailable) {
        status = {AnalysisSubscriptionState::Unavailable,
                  error.value_or(AnalysisError{AnalysisErrorCode::Unavailable, "The requested analysis output is unavailable."})};
      } else if (status.state != AnalysisSubscriptionState::Waiting) {
        status = {AnalysisSubscriptionState::Paused, {}};
      }
    }
    ready.notify_all();
  }

  bool CanAccept(std::uint64_t offered_generation, std::optional<std::uint32_t> platform_dropped) {
    std::lock_guard lock(mutex);
    if (status.state != AnalysisSubscriptionState::Running || offered_generation != generation) {
      ++stats.stale_generation;
      return false;
    }
    if (platform_dropped) stats.platform_dropped = stats.platform_dropped.value_or(0) + *platform_dropped;
    const auto now = std::chrono::steady_clock::now();
    if (effective->max_fps && last_offer &&
        std::chrono::duration<double>(now - *last_offer).count() < 1.0 / *effective->max_fps) {
      ++stats.rate_limited;
      return false;
    }
    if ((inline_delivery || effective->pending_capacity == 0) &&
        (in_flight >= effective->max_in_flight || delivering || !pending.empty())) {
      ++stats.in_flight_limit;
      return false;
    }
    if (effective->pending_capacity && pending.size() >= effective->pending_capacity &&
        effective->backpressure == AnalysisBackpressure::DropIncoming) {
      ++stats.queue_full;
      return false;
    }
    return true;
  }

  void PoolExhausted() {
    std::lock_guard lock(mutex);
    ++stats.pool_exhausted;
  }

  bool DropOldestPending(std::uint64_t offered_generation) {
    std::lock_guard lock(mutex);
    if (offered_generation != generation || !effective || pending.empty() ||
        effective->backpressure != AnalysisBackpressure::KeepLatest) return false;
    pending.pop_front();
    ++stats.pending_replaced;
    return true;
  }

  void Push(std::shared_ptr<const AnalysisFrameData> frame) {
    std::shared_ptr<const AnalysisFrameUse> delivery;
    {
      std::lock_guard lock(mutex);
      // Preparing a representation can overlap with cancellation or a generation change.
      if (status.state != AnalysisSubscriptionState::Running || frame->info.id.generation != generation) {
        ++stats.stale_generation;
        return;
      }
      last_offer = std::chrono::steady_clock::now();
      if (inline_delivery) {
        if (delivering || in_flight >= effective->max_in_flight) {
          ++stats.in_flight_limit;
          return;
        }
        delivery = Admit(std::move(frame));
      } else {
#if !defined(__EMSCRIPTEN__) || defined(__EMSCRIPTEN_PTHREADS__)
        if (effective->pending_capacity == 0) {
          if (delivering || in_flight >= effective->max_in_flight || !pending.empty()) {
            ++stats.in_flight_limit;
            return;
          }
        } else if (pending.size() >= effective->pending_capacity) {
          if (effective->backpressure == AnalysisBackpressure::DropIncoming) {
            ++stats.queue_full;
            return;
          }
          pending.pop_front();
          ++stats.pending_replaced;
        }
        if (!worker_started) {
          std::thread([self = shared_from_this()] { self->Work(); }).detach();
          worker_started = true;
        }
        pending.push_back(std::move(frame));
        ready.notify_one();
#else
        ++stats.in_flight_limit;
#endif
      }
    }
    if (delivery) Deliver(std::move(delivery));
  }

  void Close() {
    std::map<std::uint64_t, CallbackCompletion<void>> complete;
    {
      std::lock_guard lock(mutex);
      if (status.state == AnalysisSubscriptionState::Closed) return;
      status = {AnalysisSubscriptionState::Cancelling, {}};
      pending.clear();
      effective.reset();
      if (!delivering) {
        status.state = AnalysisSubscriptionState::Closed;
        complete.swap(waiters);
      }
      ready.notify_all();
    }
    for (const auto& waiter : complete) waiter.second.Complete();
  }

  std::uint64_t Wait(CallbackCompletion<void> complete) {
    std::unique_lock lock(mutex);
    if (status.state != AnalysisSubscriptionState::Closed) {
      const auto request = ++last_waiter;
      waiters.emplace(request, std::move(complete));
      return request;
    }
    lock.unlock();
    complete.Complete();
    return 0;
  }

  void CancelWait(std::uint64_t request) {
    std::lock_guard lock(mutex);
    waiters.erase(request);
  }

  void Released() {
    std::lock_guard lock(mutex);
    --in_flight;
    ready.notify_one();
  }

  const std::optional<AnalysisOutputId> output;
  const AnalysisDelivery requested;
  const AnalysisFrameCallback callback;
  mutable std::mutex mutex;
  AnalysisSubscriptionStatus status{AnalysisSubscriptionState::Waiting, {}};
  AnalysisStats stats;
  std::optional<AnalysisDelivery> effective;

private:
  std::shared_ptr<const AnalysisFrameUse> Admit(std::shared_ptr<const AnalysisFrameData> frame) {
    auto use = std::make_shared<AnalysisFrameUse>(std::move(frame));
    if (use->data->gpu) use->gpu_busy = std::make_shared<std::atomic<bool>>(false);
    use->slot = std::make_shared<AnalysisFrameSlot>();
    use->slot->subscriber = weak_from_this();
    ++in_flight;
    ++stats.delivered;
    delivering = true;
    return use;
  }

  void Deliver(std::shared_ptr<const AnalysisFrameUse> use) {
    std::optional<AnalysisError> error;
    try {
      const auto& sample = *use->data;
      callback(AnalysisFrameView(use.get(), (sample.map_cpu ? cpu_bit : 0) | (sample.gpu ? gpu_bit : 0)));
    } catch (const std::exception& failure) {
      error = AnalysisError{AnalysisErrorCode::CallbackFailed, failure.what()};
    } catch (...) {
      error = AnalysisError{AnalysisErrorCode::CallbackFailed, "The analysis callback failed."};
    }
    use.reset();

    std::map<std::uint64_t, CallbackCompletion<void>> complete;
    {
      std::lock_guard lock(mutex);
      delivering = false;
      if (status.state == AnalysisSubscriptionState::Cancelling) {
        status.state = AnalysisSubscriptionState::Closed;
        complete.swap(waiters);
      } else if (error) {
        status = {AnalysisSubscriptionState::Failed, std::move(error)};
        effective.reset();
        pending.clear();
      }
      ready.notify_all();
    }
    for (const auto& waiter : complete) waiter.second.Complete();
  }

  void Work() {
    for (;;) {
      std::shared_ptr<const AnalysisFrameUse> delivery;
      {
        std::unique_lock lock(mutex);
        ready.wait(lock, [&] {
          return status.state == AnalysisSubscriptionState::Closed || status.state == AnalysisSubscriptionState::Failed ||
              (effective && !delivering && !pending.empty() && in_flight < effective->max_in_flight);
        });
        if (status.state == AnalysisSubscriptionState::Closed || status.state == AnalysisSubscriptionState::Failed) return;
        try {
          delivery = Admit(std::move(pending.front()));
          pending.pop_front();
        } catch (...) {
          status = {AnalysisSubscriptionState::Failed,
                    AnalysisError{AnalysisErrorCode::CaptureFailed, "Cannot deliver an analysis frame."}};
          effective.reset();
          pending.clear();
          return;
        }
      }
      Deliver(std::move(delivery));
    }
  }

  std::condition_variable ready;
  std::deque<std::shared_ptr<const AnalysisFrameData>> pending;
  std::map<std::uint64_t, CallbackCompletion<void>> waiters;
  std::uint64_t last_waiter = 0;
  std::optional<std::chrono::steady_clock::time_point> last_offer;
  std::uint64_t generation = 0;
  std::size_t in_flight = 0;
  bool delivering = false;
  bool inline_delivery = false;
  bool worker_started = false;
};

AnalysisFrameSlot::~AnalysisFrameSlot() {
  if (auto owner = subscriber.lock()) owner->Released();
}

namespace {

Task<void> WaitForSubscription(std::shared_ptr<AnalysisSubscriptionData> state) {
  if (state) {
    co_await AwaitCallback<void>([state](CallbackCompletion<void> complete) -> std::function<void()> {
      const auto request = state->Wait(std::move(complete));
      return [weak = std::weak_ptr(state), request] {
        if (auto owner = weak.lock()) owner->CancelWait(request);
      };
    });
  }
}

} // namespace

namespace {

class ScopedFrames final : public std::enable_shared_from_this<ScopedFrames> {
public:
  std::shared_ptr<void> Reserve(std::uint64_t run) {
    {
      std::lock_guard lock(mutex_);
      ++counts_[run];
    }
    return std::shared_ptr<void>(this, [pool = shared_from_this(), run](void*) {
      std::lock_guard lock(pool->mutex_);
      const auto active = pool->counts_.find(run);
      if (--active->second == 0) {
        pool->counts_.erase(active);
        pool->ready_.notify_all();
      }
    });
  }

  void Wait(std::uint64_t run) {
    std::unique_lock lock(mutex_);
    ready_.wait(lock, [&] { return !counts_.contains(run); });
  }

private:
  std::mutex mutex_;
  std::condition_variable ready_;
  std::map<std::uint64_t, unsigned> counts_;
};

} // namespace

struct AnalysisHub::Impl {
  explicit Impl(std::function<void()> notify) : changed(std::move(notify)) {}

  void Refresh() {
    std::erase_if(subscribers, [](const auto& subscriber) { return subscriber.expired(); });
    for (const auto& reference : subscribers) {
      if (auto subscriber = reference.lock()) {
        auto match = std::ranges::find_if(selection.bindings, [&](const auto& binding) {
          return binding.output.id == subscriber->output;
        });
        subscriber->Update(status.state, match == selection.bindings.end() ? nullptr : &*match, status.error);
      }
    }
  }

  void ResetOutputs() {
    sources.clear();
    selection = {};
    sequences.clear();
    status.format.reset();
    status.generation.reset();
  }

  void Commit(Selection selected) {
    selection = std::move(selected);
    sequences.clear();
    status.format.reset();
    if (selection.bindings.empty()) {
      status.state = AnalysisState::Unavailable;
      status.generation.reset();
      status.error = AnalysisError{AnalysisErrorCode::Unavailable, "No requested analysis output is available."};
    } else {
      status.state = AnalysisState::Running;
      status.generation = selection.bindings.front().output.generation;
      status.error.reset();
      if (std::holds_alternative<AnalysisOptions>(*config)) {
        const auto& binding = selection.bindings.front();
        const auto& candidate = binding.candidates.front();
        const auto& representation = candidate.representation;
        status.format = AnalysisFormat{*candidate.input, representation.format, binding.output.source_format,
                                       representation.retention, binding.output.dispatch, representation.gpu_interop};
      }
    }
    Refresh();
  }

  struct Sequence {
    std::uint64_t source;
    std::uint64_t value;
    std::uint64_t clock;
    std::optional<std::uint32_t> last_platform_sequence;
  };

  std::mutex mutex;
  std::function<void()> changed;
  std::optional<AnalysisConfig> config;
  AnalysisStatus status;
  Selection selection;
  std::vector<AnalysisSource> sources;
  std::vector<Sequence> sequences;
  std::uint64_t next_clock = 0;
  std::uint64_t next_sample = 0;
  std::vector<std::weak_ptr<AnalysisSubscriptionData>> subscribers;
  std::shared_ptr<ScopedFrames> scoped_frames = std::make_shared<ScopedFrames>();
  std::shared_ptr<std::atomic<std::size_t>> reservations = std::make_shared<std::atomic<std::size_t>>(0);
  std::uint64_t run = 0;
  std::uint64_t generation = 0;
  bool closed = false;
};

AnalysisHub::AnalysisHub(std::function<void()> changed) : impl_(std::make_unique<Impl>(std::move(changed))) {}
AnalysisHub::~AnalysisHub() { Close(); }

AnalysisResult<AnalysisSubscription> AnalysisHub::Subscribe(std::optional<AnalysisOutputId> output,
                                                            AnalysisDelivery delivery, AnalysisFrameCallback callback) {
  if (!callback || output == 0 || delivery.max_in_flight == 0 || !ValidRate(delivery.max_fps)) {
    return AnalysisResult<AnalysisSubscription>::Failure({AnalysisErrorCode::InvalidArgument, "Invalid analysis subscription."});
  }
  std::lock_guard lock(impl_->mutex);
  if (impl_->closed)
    return AnalysisResult<AnalysisSubscription>::Failure({AnalysisErrorCode::Interrupted, "The camera session is closed."});
  auto state = std::make_shared<AnalysisSubscriptionData>(output, delivery, std::move(callback));
  impl_->subscribers.push_back(state);
  impl_->Refresh();
  return AnalysisResult<AnalysisSubscription>::Success(AnalysisSubscription(std::move(state)));
}

AnalysisStatus AnalysisHub::Status() const {
  std::lock_guard lock(impl_->mutex);
  return impl_->status;
}

AnalysisOutputStatus AnalysisHub::Outputs() const {
  std::lock_guard lock(impl_->mutex);
  AnalysisOutputStatus result{impl_->selection.profile, {}};
  for (const auto& binding : impl_->selection.bindings) result.outputs.push_back(binding.output);
  return result;
}

void AnalysisHub::SetState(AnalysisState state, std::optional<AnalysisError> error) {
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->closed || (impl_->status.state == state && impl_->status.error == error)) return;
    impl_->ResetOutputs();
    impl_->status.state = state;
    impl_->status.error = std::move(error);
    impl_->Refresh();
  }
  if (impl_->changed) impl_->changed();
}

void AnalysisHub::SetReconfigurationPending(bool pending) {
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->closed || impl_->status.reconfiguration_pending == pending) return;
    impl_->status.reconfiguration_pending = pending;
  }
  if (impl_->changed) impl_->changed();
}

void AnalysisHub::Begin(std::uint64_t run, const std::optional<AnalysisConfig>& config) {
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->closed) return;
    impl_->ResetOutputs();
    impl_->run = run;
    impl_->config = config;
    impl_->status = {};
    if (config && ValidConfig(*config)) {
      impl_->status.state = AnalysisState::Negotiating;
    } else if (config) {
      impl_->status.state = AnalysisState::Unavailable;
      impl_->status.error = AnalysisError{AnalysisErrorCode::InvalidArgument, "Invalid analysis configuration."};
      impl_->config.reset();
    }
    impl_->Refresh();
  }
  if (impl_->changed) impl_->changed();
}

bool AnalysisHub::Reconfigure(const AnalysisConfig& config) {
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->closed || !impl_->config || impl_->sources.empty() || !ValidConfig(config)) return false;
    auto next = Select(config, impl_->sources, impl_->generation + 1);
    if (next.bindings.empty()) return false;
    // A reopen may supply the preferred input, output profile, or capture settings.
    if (const auto* common = std::get_if<AnalysisOptions>(&config)) {
      if (next.bindings.front().candidates.front().input != common->preferred_inputs.front()) return false;
    } else {
      if (next.profile != 0) return false;
      const auto& profile = std::get<AdvancedAnalysisOptions>(config).preferred_profiles.front();
      for (const auto& request : profile.outputs) {
        if (request.preferred_pixel_width || request.preferred_fps) return false;
      }
    }
    impl_->config = config;
    ++impl_->generation;
    impl_->Commit(std::move(next));
  }
  if (impl_->changed) impl_->changed();
  return true;
}

void AnalysisHub::Close() {
  std::lock_guard lock(impl_->mutex);
  if (impl_->closed) return;
  impl_->closed = true;
  impl_->ResetOutputs();
  impl_->config.reset();
  impl_->status = {};
  for (const auto& reference : impl_->subscribers) {
    if (auto subscriber = reference.lock()) subscriber->Close();
  }
  impl_->subscribers.clear();
}

void AnalysisHub::DrainScopedFrames(std::uint64_t run) {
  impl_->scoped_frames->Wait(run);
}

bool AnalysisHub::AcceptsCandidate(std::uint64_t run, const AnalysisCandidate& candidate) const {
  std::lock_guard lock(impl_->mutex);
  if (impl_->closed || impl_->run != run || !impl_->config) return false;
  if (const auto* options = std::get_if<AnalysisOptions>(&*impl_->config))
    return Allows(options->minimum_retention, candidate.representation.retention) &&
        candidate.input && std::ranges::find(options->preferred_inputs, *candidate.input) != options->preferred_inputs.end();
  for (const auto& profile : std::get<AdvancedAnalysisOptions>(*impl_->config).preferred_profiles) {
    for (const auto& output : profile.outputs) {
      for (const auto& request : output.representations) {
        if (Matches(request, candidate)) return true;
      }
    }
  }
  return false;
}

std::optional<std::uint64_t> AnalysisHub::PreferredSource(std::uint64_t run,
                                                         std::span<const AnalysisSource> alternatives) const {
  std::lock_guard lock(impl_->mutex);
  if (impl_->closed || impl_->run != run || !impl_->config) return {};
  std::optional<std::uint64_t> best;
  std::vector<std::size_t> best_rank;
  for (const auto& source : alternatives) {
    const auto selected = Select(*impl_->config, std::span(&source, 1), 0);
    if (selected.bindings.empty()) continue;
    auto rank = SelectionRank(*impl_->config, selected);
    if (!best || rank < best_rank) {
      best = source.id;
      best_rank = std::move(rank);
    }
  }
  return best;
}

void AnalysisHub::Configure(std::uint64_t run, std::vector<AnalysisSource> sources) {
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->closed || run != impl_->run || !impl_->config ||
        (impl_->status.state != AnalysisState::Negotiating && impl_->status.state != AnalysisState::Running &&
         impl_->status.state != AnalysisState::Unavailable) ||
        (impl_->status.state != AnalysisState::Negotiating && sources == impl_->sources)) return;
    const auto generation = ++impl_->generation;
    impl_->sources = std::move(sources);
    impl_->Commit(Select(*impl_->config, impl_->sources, generation));
  }
  if (impl_->changed) impl_->changed();
}

void AnalysisHub::Offer(std::uint64_t run, std::uint64_t source, std::optional<std::chrono::nanoseconds> capture_time,
                        const Factory& make, std::optional<std::uint32_t> platform_sequence) noexcept {
  struct Delivery {
    std::vector<AnalysisCandidate> candidates;
    std::vector<std::shared_ptr<AnalysisSubscriptionData>> subscribers;
    std::shared_ptr<void> scoped;
  };
  try {
    std::vector<Delivery> deliveries;
    AnalysisFrameInfo info;
    {
      std::lock_guard lock(impl_->mutex);
      if (impl_->closed || impl_->run != run || impl_->status.state != AnalysisState::Running) return;
      auto sequence = std::ranges::find(impl_->sequences, source, &Impl::Sequence::source);
      if (sequence == impl_->sequences.end())
        sequence = impl_->sequences.insert(sequence, {source, 0, ++impl_->next_clock});
      info.id = {*impl_->status.generation, source, ++sequence->value};
      info.source_sample_id = ++impl_->next_sample;
      if (capture_time) info.capture_time = AnalysisCaptureTime{*capture_time, sequence->clock, {}};
      std::optional<std::uint32_t> platform_dropped;
      if (platform_sequence) {
        // Unsigned subtraction handles sequence rollover. Ignore a counter that jumps backwards.
        const auto distance = *platform_sequence - sequence->last_platform_sequence.value_or(*platform_sequence);
        platform_dropped = distance > 0 && distance <= std::numeric_limits<std::int32_t>::max() ? distance - 1 : 0;
        sequence->last_platform_sequence = platform_sequence;
      }

      for (const auto& binding : impl_->selection.bindings) {
        if (binding.output.stream_id != source) continue;
        for (const auto& reference : impl_->subscribers) {
          if (auto subscriber = reference.lock(); subscriber && subscriber->output == binding.output.id &&
              subscriber->CanAccept(info.id.generation, platform_dropped)) {
            auto delivery = std::ranges::find_if(deliveries, [&](const auto& slot) { return slot.candidates == binding.candidates; });
            if (delivery == deliveries.end()) {
              delivery = deliveries.insert(deliveries.end(), {binding.candidates, {}, {}});
              // Register the borrow under the lock that also closes admission for this generation.
              if (std::ranges::any_of(binding.candidates, [](const auto& candidate) {
                    return candidate.representation.retention == AnalysisRetention::Scoped;
                  })) delivery->scoped = impl_->scoped_frames->Reserve(run);
            }
            delivery->subscribers.push_back(std::move(subscriber));
          }
        }
      }
    }

    for (const auto& delivery : deliveries) {
      const auto& count = impl_->reservations;
      const auto reserve = [&] {
        if (count->fetch_add(1, std::memory_order_relaxed) < frame_budget) return true;
        count->fetch_sub(1, std::memory_order_relaxed);
        return false;
      };
      bool reserved = reserve();
      // A pending frame can own the last slot. KeepLatest can reclaim it before preparing a newer sample.
      for (const auto& subscriber : delivery.subscribers) {
        if (reserved) break;
        if (subscriber->DropOldestPending(info.id.generation)) reserved = reserve();
      }
      if (!reserved) {
        for (const auto& subscriber : delivery.subscribers) subscriber->PoolExhausted();
        continue;
      }
      std::shared_ptr<void> reservation(count.get(), [count](void*) { count->fetch_sub(1, std::memory_order_relaxed); });
      auto frame = std::make_shared<AnalysisFrameData>();
      frame->info = info;
      frame->scoped = delivery.scoped;
      frame->reservation = std::move(reservation);
      unsigned expected = 0;
      for (const auto& candidate : delivery.candidates) {
        const auto access = AnalysisAccessBit(candidate.representation.access);
        expected |= access;
        if (candidate.representation.retention == AnalysisRetention::Retainable) frame->retainable |= access;
      }
      make(*frame, delivery.candidates);
      const auto provided = (frame->map_cpu ? cpu_bit : 0) | (frame->gpu ? gpu_bit : 0);
      if (expected != provided) continue;
      for (const auto& subscriber : delivery.subscribers) subscriber->Push(frame);
    }
  } catch (...) {
    // Analysis failures must not unwind through preview or recording.
  }
}

AnalysisImageInfo AnalysisImage(AnalysisPixelFormat format, std::uint32_t width, std::uint32_t height,
                               PreviewRotation rotation, bool mirrored) {
  return {.format = format, .pixel_width = width, .pixel_height = height, .visible = {0, 0, width, height},
          .rotation = rotation, .mirrored = mirrored, .range = media::ColorRange::Unknown,
          .primaries = media::ColorPrimaries::Unknown, .transfer = media::ColorTransfer::Unknown,
          .matrix = media::ColorMatrix::Unknown};
}

void SetAnalysisBytes(AnalysisFrameData& frame, AnalysisImageInfo image,
                      std::shared_ptr<std::vector<std::byte>> bytes, std::size_t pixel_stride) {
  frame.map_cpu = [image, bytes = std::move(bytes), pixel_stride](const AnalysisCpuVisitor& visit) {
    const AnalysisPlaneView plane{*bytes, 0, static_cast<std::ptrdiff_t>(image.pixel_width * pixel_stride), pixel_stride,
                                  image.pixel_width, image.pixel_height, 8, 0};
    visit(image, std::span(&plane, 1));
    return AnalysisResult<void>::Success();
  };
}

void SetAnalysisColorLuma(AnalysisFrameData& frame, AnalysisImageInfo image, const std::byte* first_row,
                          std::ptrdiff_t stride, bool red_first) {
  auto bytes = std::make_shared<std::vector<std::byte>>(static_cast<std::size_t>(image.pixel_width) * image.pixel_height);
  const unsigned red = red_first ? 0 : 2;
  const unsigned blue = red_first ? 2 : 0;
  for (std::uint32_t y = 0; y < image.pixel_height; ++y) {
    const auto* pixel = reinterpret_cast<const unsigned char*>(first_row + static_cast<std::ptrdiff_t>(y) * stride);
    auto* row = bytes->data() + static_cast<std::size_t>(y) * image.pixel_width;
    for (std::uint32_t x = 0; x < image.pixel_width; ++x, pixel += 4)
      row[x] = static_cast<std::byte>((77u * pixel[red] + 150u * pixel[1] + 29u * pixel[blue] + 128u) >> 8);
  }
  image.format = AnalysisPixelFormat::Luma8;
  image.range = media::ColorRange::Full;
  SetAnalysisBytes(frame, std::move(image), std::move(bytes), 1);
}

const AnalysisGpuData& AnalysisGpuAccess::Get(const AnalysisGpuFrame& frame) { return *frame.frame_->data->gpu; }
std::shared_ptr<const void> AnalysisGpuAccess::HoldForSubmission(const AnalysisGpuFrame& frame) {
  const auto* source = frame.frame_;
  const auto use = source->data->retainable & gpu_bit ? source->RetainRepresentations(gpu_bit) : source->shared_from_this();
  if (use->gpu_busy->exchange(true)) {
    if (auto subscriber = use->slot->subscriber.lock()) {
      std::lock_guard lock(subscriber->mutex);
      ++subscriber->stats.gpu_busy;
    }
    return {};
  }
  // The adapter releases this hold after its GPU reads finish, opening the submission slot again.
  return std::shared_ptr<const void>(use.get(), [use](const void*) { use->gpu_busy->store(false); });
}

} // namespace huxerui::camera::detail

namespace huxerui::camera {

AnalysisGpuInterop AnalysisGpuFrame::Interop() const noexcept { return detail::AnalysisGpuAccess::Get(*this).interop; }
const AnalysisImageInfo& AnalysisGpuFrame::ImageInfo() const noexcept { return detail::AnalysisGpuAccess::Get(*this).image; }

AnalysisFrameLease::AnalysisFrameLease(std::shared_ptr<const detail::AnalysisFrameUse> frame, unsigned representations)
    : frame_(std::move(frame)), representations_(representations) {}
AnalysisFrameLease::AnalysisFrameLease(AnalysisFrameLease&&) noexcept = default;
AnalysisFrameLease& AnalysisFrameLease::operator=(AnalysisFrameLease&&) noexcept = default;
AnalysisFrameLease::~AnalysisFrameLease() = default;
AnalysisFrameView AnalysisFrameLease::View() const & { return AnalysisFrameView(frame_.get(), representations_); }

AnalysisFrameView::AnalysisFrameView(const detail::AnalysisFrameUse* frame, unsigned representations)
    : frame_(frame), representations_(representations) {}
const AnalysisFrameInfo& AnalysisFrameView::Info() const noexcept { return frame_->data->info; }

AnalysisResult<void> AnalysisFrameView::WithCpuPlanes(const AnalysisCpuVisitor& visit) const {
  if (!visit) return AnalysisResult<void>::Failure({AnalysisErrorCode::InvalidArgument, "An analysis plane visitor is required."});
  if (!(representations_ & detail::AnalysisAccessBit(AnalysisAccess::Cpu)))
    return AnalysisResult<void>::Failure({AnalysisErrorCode::Unavailable, "The frame does not provide CPU planes."});
  return frame_->data->map_cpu(visit);
}

const AnalysisGpuFrame* AnalysisFrameView::Gpu() const noexcept {
  return representations_ & detail::AnalysisAccessBit(AnalysisAccess::Gpu) ? &frame_->gpu : nullptr;
}

AnalysisResult<AnalysisFrameLease> AnalysisFrameView::TryRetain() const { return Retain(representations_); }
AnalysisResult<AnalysisFrameLease> AnalysisFrameView::TryRetain(AnalysisAccess access) const {
  return Retain(detail::AnalysisAccessBit(access));
}

AnalysisResult<AnalysisFrameLease> AnalysisFrameView::Retain(unsigned representations) const {
  if ((representations_ & representations) != representations ||
      (frame_->data->retainable & representations) != representations)
    return AnalysisResult<AnalysisFrameLease>::Failure({AnalysisErrorCode::Unavailable, "The requested analysis frame cannot be retained."});
  return AnalysisResult<AnalysisFrameLease>::Success(AnalysisFrameLease(frame_->RetainRepresentations(representations), representations));
}

AnalysisSubscription::AnalysisSubscription(std::shared_ptr<detail::AnalysisSubscriptionData> state) : state_(std::move(state)) {}
AnalysisSubscription::AnalysisSubscription(AnalysisSubscription&&) noexcept = default;
AnalysisSubscription& AnalysisSubscription::operator=(AnalysisSubscription&& other) noexcept {
  if (this != &other) {
    Cancel();
    state_ = std::move(other.state_);
  }
  return *this;
}
AnalysisSubscription::~AnalysisSubscription() { Cancel(); }

AnalysisSubscriptionStatus AnalysisSubscription::Status() const {
  if (!state_) return {AnalysisSubscriptionState::Closed, {}};
  std::lock_guard lock(state_->mutex);
  return state_->status;
}

AnalysisStats AnalysisSubscription::Stats() const {
  if (!state_) return {};
  std::lock_guard lock(state_->mutex);
  return state_->stats;
}

std::optional<AnalysisDelivery> AnalysisSubscription::EffectiveDelivery() const {
  if (!state_) return {};
  std::lock_guard lock(state_->mutex);
  return state_->effective;
}

void AnalysisSubscription::Cancel() {
  if (state_) state_->Close();
}

Task<void> AnalysisSubscription::WaitClosedAsync() const { return detail::WaitForSubscription(state_); }

} // namespace huxerui::camera
