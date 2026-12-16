#include "../includes/NSFW.h"
#if defined(NSFW_TEST_SLOW_1) && (defined(__linux__) || defined(__FreeBSD__))
#include "../includes/linux/InotifyDispatch.h"
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <optional>
#include <thread>

namespace {
  // The deliveries alive in the process, across every environment, so a test can tell that none outlives its
  // environment.
  std::atomic<int64_t> liveDeliveries{0};
  std::atomic<uint64_t> queuedErrors{0};

  struct DeliveryCount {
    DeliveryCount() { liveDeliveries.fetch_add(1, std::memory_order_relaxed); }
    ~DeliveryCount() { liveDeliveries.fetch_sub(1, std::memory_order_relaxed); }
    DeliveryCount(const DeliveryCount &) = delete;
    DeliveryCount &operator=(const DeliveryCount &) = delete;
  };
}

struct NSFW::EventDelivery {
  EventDelivery(std::shared_ptr<EventBatch> batch, std::shared_ptr<EventQueue> queue):
    batch(std::move(batch)), queue(std::move(queue)) {}
  // However it ends, its events no longer wait for JavaScript.
  ~EventDelivery() { queue->releaseBatch(*batch); }
  EventDelivery(const EventDelivery &) = delete;
  EventDelivery &operator=(const EventDelivery &) = delete;

  std::shared_ptr<EventBatch> batch;
  std::shared_ptr<EventQueue> queue;
  DeliveryCount count;
};

struct NSFW::RunDelivery {
  struct Reload {
    Napi::Promise::Deferred deferred;
    uint64_t jobId;
  };
  WatchError error;
  NSFW *watcher;
  uint64_t runId;
  std::optional<Reload> reload;
  DeliveryCount count;
};

static const WatchError RELOAD_STOPPED = {"Cannot reload Git ignore rules on a stopped or stopping watcher"};

// One run of the watcher, from a successful start() until stop(), a watcher error or teardown. It owns the native interface, the
// delivery thread and the thread-safe functions that thread calls, so a run is created and destroyed as one unit. The
// delivery thread releases the thread-safe functions when it ends, whether stopped or after a watcher error, and only
// then do they stop keeping the event loop alive.
class NSFW::Run {
  public:
    Run(
      std::unique_ptr<NativeInterface> nativeInterface,
      std::shared_ptr<EventQueue> queue,
      uint32_t debounceMS,
      EventCallback eventCallback,
      RunCallback runCallback,
      NSFW *watcher,
      uint64_t runId
    ):
      mInterface(std::move(nativeInterface)),
      mQueue(queue),
      mDebounceMS(debounceMS),
      mEventCallback(eventCallback),
      mRunCallback(runCallback),
      mWatcher(watcher),
      mRunId(runId)
    {
      // A stop of the previous run must not end this one. Its other wakes would only cost a check, which the thread
      // makes anyway when it starts.
      mQueue->resetWakes();
      // Last, so that a failure leaves the thread-safe functions unreleased for the caller to release.
      mThread = std::thread(&Run::deliver, this);
    }

    ~Run() {
      mQueue->wake(EventQueue::WAKE_STOP);
      mThread.join();
    }

    std::future<bool> updateExcludedPaths(const std::vector<std::string> &excludedPaths) {
      std::lock_guard<std::mutex> lock(mLock);
      return mInterface->updateExcludedPaths(excludedPaths);
    }

    void updateExcludedPatterns(const std::vector<std::string> &excludedPatterns) {
      std::lock_guard<std::mutex> lock(mLock);
      mInterface->updateExcludedPatterns(excludedPatterns);
    }

    WatchError reloadGitignore(Napi::Promise::Deferred deferred, uint64_t jobId) {
      std::lock_guard<std::mutex> lock(mLock);
      if (!mTerminalError.message.empty()) return mTerminalError;
      mReloads.push_back({{deferred, jobId}, mInterface->reloadGitignore()});
      mQueue->wake(EventQueue::WAKE_RELOAD);
      return {};
    }

  private:
    void deliver();
    bool reportError();
    void deliverEvents(std::shared_ptr<EventBatch> batch);
    void deliverReloads(const WatchError &terminalError = {});
    void deliverRunResult(WatchError error, std::optional<RunDelivery::Reload> reload = std::nullopt);

    std::unique_ptr<NativeInterface> mInterface;
    std::shared_ptr<EventQueue> mQueue;
    uint32_t mDebounceMS;
    EventCallback mEventCallback;
    RunCallback mRunCallback;
    // Guards mInterface, mReloads and mTerminalError.
    std::mutex mLock;
    struct PendingReload {
      RunDelivery::Reload request;
      std::future<WatchError> completion;
    };
    std::vector<PendingReload> mReloads;
    WatchError mTerminalError;
    std::thread mThread;
    NSFW *mWatcher;
    uint64_t mRunId;
};

// The values of nsfw.kinds.
static uint32_t toJsKind(PathFilter::Kind kind) {
  switch (kind) {
    case PathFilter::Kind::FILE: return 0;
    case PathFilter::Kind::DIRECTORY: return 1;
    case PathFilter::Kind::UNKNOWN: return 2;
  }
  return 2;
}

// Sleeps until the queue wakes it: an idle watcher costs no wakeups. The first events after a quiet period are
// delivered as they come; the ones that follow a delivery wait until debounceMS after it, and go together, unless they
// fill half of the room maxQueuedEvents leaves first. An error is reported as soon as it is recorded, even while they
// wait, and the events still queued are dropped with the run.
void NSFW::Run::deliver() {
  using Clock = std::chrono::steady_clock;
  // What came before the thread waited, an error recorded while the watcher started say, is checked for first.
  unsigned woken = EventQueue::WAKE_EVENTS | EventQueue::WAKE_ERROR;
  bool eventsPending = false;
  Clock::time_point quietUntil = Clock::time_point::min();
  for (;;) {
    if (woken & EventQueue::WAKE_STOP) break;
    if ((woken & (EventQueue::WAKE_ERROR | EventQueue::WAKE_RELOAD)) && reportError()) break;
    if (woken & EventQueue::WAKE_RELOAD) deliverReloads();
    eventsPending = eventsPending || (woken & EventQueue::WAKE_EVENTS);
    // A flush wake is only a hint: the queue tells whether one is still due.
    if (eventsPending && (Clock::now() >= quietUntil || ((woken & EventQueue::WAKE_FLUSH) && mQueue->flushDue()))) {
      eventsPending = false;
      // A watcher only notices some errors between its own reads (a directory above the root renamed, say), and one
      // read can take long: none of the events it queued go out under a path that is known to lead elsewhere.
      if (reportError()) break;
      auto batch = mQueue->dequeueAll();
      if (batch != nullptr) {
        deliverEvents(std::move(batch));
        quietUntil = Clock::now() + std::chrono::milliseconds(mDebounceMS);
      }
    }
    constexpr unsigned runWakes = EventQueue::WAKE_STOP | EventQueue::WAKE_ERROR | EventQueue::WAKE_RELOAD;
    woken = eventsPending
      ? mQueue->waitForWake(runWakes | EventQueue::WAKE_FLUSH, quietUntil)
      : mQueue->waitForWake(runWakes | EventQueue::WAKE_EVENTS);
  }

  deliverReloads(RELOAD_STOPPED);
  // Once released, and their queued calls delivered, the callbacks stop keeping the event loop alive.
  mRunCallback.Release();
  mEventCallback.Release();
}

// Whether the watcher has failed or the queue overflowed, which ends the run.
bool NSFW::Run::reportError() {
  WatchError error;
  {
    std::lock_guard<std::mutex> lock(mLock);
    if (mInterface->hasErrored()) {
      error = mInterface->getError();
    } else if (mQueue->overflowed()) {
      error = EVENT_QUEUE_OVERFLOW;
    } else {
      return false;
    }
  }
  deliverRunResult(error);
  deliverReloads(error);
  return true;
}

void NSFW::Run::deliverRunResult(WatchError error, std::optional<RunDelivery::Reload> reload) {
  auto delivery = std::unique_ptr<RunDelivery>(new RunDelivery{ std::move(error), mWatcher, mRunId, reload, {} });
  if (mRunCallback.NonBlockingCall(delivery.get()) == napi_ok) {
    delivery.release();
    // Let tests wait until the error callback has been queued.
    if (!reload) queuedErrors.fetch_add(1, std::memory_order_relaxed);
  }
}

void NSFW::Run::deliverReloads(const WatchError &terminalError) {
  std::lock_guard<std::mutex> lock(mLock);
  if (mTerminalError.message.empty()) mTerminalError = terminalError;
  for (auto i = mReloads.begin(); i != mReloads.end();) {
    if (mTerminalError.message.empty() && i->completion.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
      ++i;
      continue;
    }
    deliverRunResult(mTerminalError.message.empty() ? i->completion.get() : mTerminalError, i->request);
    i = mReloads.erase(i);
  }
}

static const char *watchErrorReasonName(WatchErrorReason reason) {
  switch (reason) {
    case WatchErrorReason::ROOT_CHANGED: return "root-changed";
    case WatchErrorReason::EVENTS_LOST: return "events-lost";
    case WatchErrorReason::BACKEND_ERROR: return "backend-error";
  }
  return "backend-error";
}

static const char *lossSourceName(LossSource source) {
  switch (source) {
    case LossSource::SHARED_INOTIFY_QUEUE: return "shared-inotify-queue";
    case LossSource::PRIVATE_INOTIFY_QUEUE: return "private-inotify-queue";
    case LossSource::INOTIFY_SUBSCRIPTION_QUEUE: return "inotify-subscription-queue";
    case LossSource::DELIVERY_QUEUE: return "delivery-queue";
  }
  return "";
}

void NSFW::callRunJs(Napi::Env env, Napi::Function jsCallback, std::nullptr_t *, RunDelivery *deliveryRaw) {
  std::unique_ptr<RunDelivery> delivery(deliveryRaw);
  // Torn down: the environment's cleanup hook has already stopped the run.
  if (static_cast<napi_env>(env) == nullptr) return;
  if (delivery->reload) {
    const auto &reload = *delivery->reload;
    const WatchError &error = delivery->error;
    if (!error.message.empty()) {
      reload.deferred.Reject(Napi::Error::New(env, error.message).Value());
    } else if (delivery->watcher->mStopThroughJobId > reload.jobId ||
      delivery->watcher->mRetiredRunId >= delivery->runId) {
      reload.deferred.Reject(Napi::Error::New(env, RELOAD_STOPPED.message).Value());
    } else {
      reload.deferred.Resolve(env.Undefined());
    }
    return;
  }
  bool stopped = delivery->watcher->stopRun(delivery->runId);
  delivery->watcher->resolveRetiredUpdates();
  if (!stopped) return;
  Napi::Value jsError = Napi::Error::New(env, delivery->error.message).Value();
  Napi::Object details = Napi::Object::New(env);
  details.Set("reason", watchErrorReasonName(delivery->error.reason));
  if (delivery->error.lossSource) details.Set("lossSource", lossSourceName(*delivery->error.lossSource));
  jsCallback.Call({ jsError, details });
}

void NSFW::Run::deliverEvents(std::shared_ptr<EventBatch> batch) {
  auto delivery = std::unique_ptr<EventDelivery>(new EventDelivery(std::move(batch), mQueue));
  if (mEventCallback.NonBlockingCall(delivery.get()) == napi_ok) delivery.release();
}

void NSFW::callEventJs(Napi::Env env, Napi::Function jsCallback, std::nullptr_t *, EventDelivery *deliveryRaw) {
  std::unique_ptr<EventDelivery> delivery(deliveryRaw);
  if (static_cast<napi_env>(env) == nullptr) return;
  // Dropped by a stop or a pause since: a single-file watcher, say, establishes the state of its file again after
  // restarting or resuming. They still count until delivery releases the batch, but are freed before the callback.
  Napi::Array eventArray;
  {
    auto events = delivery->queue->takeBatch(*delivery->batch);
    if (events.empty()) return;

    int numEvents = events.size();
    eventArray = Napi::Array::New(env, numEvents);

    for (int i = 0; i < numEvents; ++i) {
      auto event = Napi::Object::New(env);
      event["action"] = Napi::Number::New(env, events[i]->type);
      event["kind"] = Napi::Number::New(env, toJsKind(events[i]->kind));
      event["directory"] = Napi::String::New(env, events[i]->fromDirectory);

      if (const auto *destination = events[i]->destination()) {
        event["oldFile"] = Napi::String::New(env, events[i]->fromFile);
        event["newDirectory"] = Napi::String::New(env, destination->directory);
        event["newFile"] = Napi::String::New(env, destination->file);
      } else {
        event["file"] = Napi::String::New(env, events[i]->fromFile);
      }

      eventArray[(uint32_t)i] = event;
    }
  }

  jsCallback.Call({ eventArray });
}

static std::vector<std::string> toStrings(Napi::Env env, Napi::Array paths, const char *notStringError) {
  std::vector<std::string> excludedPaths;
  for (uint32_t i = 0; i < paths.Length(); i++) {
    Napi::Value path = paths[i];
    if (!path.IsString()) {
      throw Napi::TypeError::New(env, notStringError);
    }
    excludedPaths.push_back(path.ToString().Utf8Value());
  }
  return excludedPaths;
}

static Napi::Array toJsArray(Napi::Env env, const std::vector<std::string> &paths) {
  Napi::Array pathArray = Napi::Array::New(env, paths.size());
  for (uint32_t i = 0; i < paths.size(); i++) {
    pathArray[i] = Napi::String::New(env, paths[i]);
  }
  return pathArray;
}

#if defined(_WIN32)
static bool isAbsoluteGitignorePath(const std::string &path) {
  const bool extended = filterpaths::startsWith(path, "//?/", true);
  const size_t drive = extended ? 4 : 0;
  if (path.size() > drive + 2 && path[drive + 1] == ':' && path[drive + 2] == '/') {
    const char letter = path[drive];
    return (letter >= 'A' && letter <= 'Z') || (letter >= 'a' && letter <= 'z');
  }
  if (filterpaths::startsWith(path, "//?/Volume{", false)) {
    return path.find("}/", 11) != std::string::npos;
  }
  const bool unc = extended ? filterpaths::startsWith(path, "//?/UNC/", false) :
    filterpaths::startsWith(path, "//", true) && !filterpaths::startsWith(path, "//./", true);
  if (!unc) return false;
  const size_t host = extended ? 8 : 2;
  const size_t share = path.find('/', host);
  return share != std::string::npos && share > host && share + 1 < path.size() && path[share + 1] != '/';
}
#else
static bool isAbsoluteGitignorePath(const std::string &path) {
  return filterpaths::isAbsolute(path);
}
#endif

static std::optional<std::string> gitignorePathOption(const Napi::Object &config, const char *name) {
  const Napi::Value value = config.Get(name);
  if (value.IsUndefined()) return std::nullopt;
  if (value.IsNull()) return std::string();
  if (value.IsString()) {
    std::string path = filterpaths::toGeneric(value.As<Napi::String>().Utf8Value());
    if (path.find('\0') == std::string::npos && isAbsoluteGitignorePath(path)) return path;
  }
  throw Napi::TypeError::New(config.Env(),
    std::string("options.gitignoreConfig.") + name + " must be an absolute path or null.");
}

static GitignoreConfig readGitignoreConfig(const Napi::Value &value) {
  if (!value.IsObject() || value.IsArray() || value.IsFunction()) {
    throw Napi::TypeError::New(value.Env(), "options.gitignoreConfig must be an object.");
  }
  const Napi::Object config = value.As<Napi::Object>();
  const Napi::Value ignoreCase = config.Get("ignoreCase");
  if (!ignoreCase.IsUndefined() && !ignoreCase.IsBoolean()) {
    throw Napi::TypeError::New(value.Env(), "options.gitignoreConfig.ignoreCase must be a boolean.");
  }
  GitignoreConfig result;
  if (ignoreCase.IsBoolean()) result.ignoreCase = ignoreCase.As<Napi::Boolean>().Value();
  result.infoExcludePath = gitignorePathOption(config, "infoExcludePath");
  result.excludesFilePath = gitignorePathOption(config, "excludesFilePath");
  return result;
}

const char *const NSFW::EVENT_CALLBACK_KEY = "__nsfwEventCallback";
const char *const NSFW::ERROR_CALLBACK_KEY = "__nsfwErrorCallback";

std::size_t NSFW::instanceCount = 0;
bool NSFW::gcEnabled = false;

NSFW::NSFW(const Napi::CallbackInfo &info):
  Napi::ObjectWrap<NSFW>(info),
  mDebounceMS(0),
  mQueue(std::make_shared<EventQueue>()),
  mPath("")
{
  Napi::Env env = info.Env();

  if (info.Length() < 1 || !info[0].IsString()) {
    throw Napi::TypeError::New(env, "Must pass a string path as the first argument to NSFW.");
  }

  mPath = info[0].ToString();

  if (info.Length() < 2 || !info[1].IsFunction()) {
    throw Napi::TypeError::New(env, "Must pass an event callback as the second parameter to NSFW.");
  }

  Napi::Function errorCallback = Napi::Function::New(env, [](const Napi::CallbackInfo &info) {});

  if (info.Length() >= 3) {
    if (!info[2].IsObject()) {
      throw Napi::TypeError::New(env, "If the third parameter to NSFW is provided, it must be an object.");
    }

    Napi::Object options = info[2].ToObject();

    // debounceMS
    Napi::Value maybeDebounceMS = options["debounceMS"];
    if (options.Has("debounceMS") && !maybeDebounceMS.IsNumber()) {
      throw Napi::TypeError::New(env, "options.debounceMS must be a number.");
    }

    if (maybeDebounceMS.IsNumber()) {
      Napi::Number temp = maybeDebounceMS.ToNumber();
      double bounds = temp.DoubleValue();
      if (bounds < 1 || bounds > 60000) {
        throw Napi::TypeError::New(env, "options.debounceMS must be >= 1 and <= 60000.");
      }

      mDebounceMS = temp;
    }

    // errorCallback
    Napi::Value maybeErrorCallback = options["errorCallback"];
    if (options.Has("errorCallback") && !maybeErrorCallback.IsFunction()) {
      throw Napi::TypeError::New(env, "options.errorCallback must be a function.");
    }

    if (maybeErrorCallback.IsFunction()) {
      errorCallback = maybeErrorCallback.As<Napi::Function>();
    }

    // excludedPaths
    Napi::Value maybeExcludedPaths = options["excludedPaths"];
    if (options.Has("excludedPaths") && !maybeExcludedPaths.IsArray()) {
      throw Napi::TypeError::New(env, "options.excludedPaths must be an array.");
    }
    if (maybeExcludedPaths.IsArray()) {
      mExcludedPaths = toStrings(
        env,
        maybeExcludedPaths.As<Napi::Array>(),
        "options.excludedPaths elements must be strings."
      );
    }

    // excludedPatterns
    Napi::Value maybeExcludedPatterns = options["excludedPatterns"];
    if (options.Has("excludedPatterns") && !maybeExcludedPatterns.IsArray()) {
      throw Napi::TypeError::New(env, "options.excludedPatterns must be an array.");
    }
    if (maybeExcludedPatterns.IsArray()) {
      mFilterOptions.excludedPatterns = toStrings(
        env,
        maybeExcludedPatterns.As<Napi::Array>(),
        "options.excludedPatterns elements must be strings."
      );
    }

    // respectGitignore
    Napi::Value maybeRespectGitignore = options["respectGitignore"];
    if (options.Has("respectGitignore") && !maybeRespectGitignore.IsBoolean()) {
      throw Napi::TypeError::New(env, "options.respectGitignore must be a boolean.");
    }
    if (maybeRespectGitignore.IsBoolean()) {
      mFilterOptions.respectGitignore = maybeRespectGitignore.As<Napi::Boolean>().Value();
    }

    const Napi::Value gitignoreConfig = options.Get("gitignoreConfig");
    if (!gitignoreConfig.IsUndefined()) {
      mFilterOptions.gitignoreConfig = readGitignoreConfig(gitignoreConfig);
    }

    // recursive: internal, the JavaScript layer sets it to watch a single file.
    Napi::Value maybeRecursive = options["recursive"];
    if (options.Has("recursive") && !maybeRecursive.IsBoolean()) {
      throw Napi::TypeError::New(env, "options.recursive must be a boolean.");
    }
    if (maybeRecursive.IsBoolean()) {
      mRecursive = maybeRecursive.As<Napi::Boolean>().Value();
    }

    // Internal diagnostic switch, set by the JS wrapper at watcher creation.
    const Napi::Value sharedInotify = options.Get("sharedInotify");
    if (!sharedInotify.IsUndefined()) {
      if (!sharedInotify.IsBoolean()) throw Napi::TypeError::New(env, "options.sharedInotify must be a boolean.");
      mSharedInotify = sharedInotify.As<Napi::Boolean>().Value();
    }

    // maxQueuedEvents
    Napi::Value maybeMaxQueuedEvents = options["maxQueuedEvents"];
    if (!maybeMaxQueuedEvents.IsUndefined()) {
      const double maxQueuedEvents =
        maybeMaxQueuedEvents.IsNumber() ? maybeMaxQueuedEvents.As<Napi::Number>().DoubleValue() : 0.0;
      // Up to Number.MAX_SAFE_INTEGER; a 32-bit build can't hold more than SIZE_MAX events anyway.
      const double maxSafeInteger = 9007199254740991.0;
      if (!(maxQueuedEvents >= 1 && maxQueuedEvents <= maxSafeInteger) ||
        std::floor(maxQueuedEvents) != maxQueuedEvents) {
        throw Napi::TypeError::New(env, "options.maxQueuedEvents must be a positive integer.");
      }
      mQueue->setMaxQueuedEvents(static_cast<std::size_t>(
        std::min<uint64_t>(static_cast<uint64_t>(maxQueuedEvents), SIZE_MAX)));
    }

    // coalesceEvents
    Napi::Value maybeCoalesceEvents = options["coalesceEvents"];
    if (options.Has("coalesceEvents") && !maybeCoalesceEvents.IsBoolean()) {
      throw Napi::TypeError::New(env, "options.coalesceEvents must be a boolean.");
    }
    if (maybeCoalesceEvents.IsBoolean()) {
      mQueue->setCoalescing(maybeCoalesceEvents.As<Napi::Boolean>().Value());
    }

    // followFileSymlinks
    Napi::Value maybeFollowFileSymlinks = options["followFileSymlinks"];
    if (options.Has("followFileSymlinks") && !maybeFollowFileSymlinks.IsBoolean()) {
      throw Napi::TypeError::New(env, "options.followFileSymlinks must be a boolean.");
    }
    if (maybeFollowFileSymlinks.IsBoolean()) {
      mFollowFileSymlinks = maybeFollowFileSymlinks.As<Napi::Boolean>().Value();
    }
  }

  // Between runs the callbacks are plain, non-enumerable properties of this object; each start() wraps them in
  // thread-safe functions owned by that run. Native references would root a callback that captures its own watcher
  // and keep the watcher alive forever; as properties they form a JS cycle the garbage collector reclaims.
  info.This().As<Napi::Object>().DefineProperties({
    Napi::PropertyDescriptor::Value(EVENT_CALLBACK_KEY, info[1], napi_default),
    Napi::PropertyDescriptor::Value(ERROR_CALLBACK_KEY, errorCallback, napi_default)
  });

  napi_add_env_cleanup_hook(env, NSFW::onEnvCleanup, this);

  if (gcEnabled) {
    instanceCount++;
  }
}

// On environment teardown (worker.terminate(), process exit) the thread-safe functions' own cleanup hooks only close
// their handles; Node frees them in the close callbacks, after every cleanup hook has run. Ending the run here, in the
// same pass, means its delivery thread never touches a freed one. This object is only finalized after that.
void NSFW::onEnvCleanup(void *data) {
  NSFW *watcher = static_cast<NSFW *>(data);
  watcher->mClosing = true;
  while (watcher->mJobs.size() > 1) {
    Job *job = watcher->mJobs.back();
    watcher->mJobs.pop_back();
    delete job;
  }
  watcher->stopRun();
}

// Ends the run under mRunLock, so a start() cannot begin while the old run's interface may still queue events. Of
// several concurrent callers only the first finds a run to end.
bool NSFW::stopRun(uint64_t runId) {
  std::lock_guard<std::mutex> lock(mRunLock);
  if (!mRun || (runId != 0 && runId != mRunId)) {
    return false;
  }
  mRun.reset();
  mRetiredRunId = mRunId;
  mQueue->clear();
  return true;
}

NSFW::~NSFW() {
  // A hook left behind would run on a destroyed object when the environment exits.
  napi_remove_env_cleanup_hook(Env(), NSFW::onEnvCleanup, this);
  stopRun();
  if (gcEnabled) {
    instanceCount--;
  }
}

NSFW::Job::Job(Napi::Env env, NSFW *nsfw):
  Napi::AsyncWorker(env, "nsfw"),
  mDeferred(Napi::Promise::Deferred::New(env)),
  mNSFW(nsfw),
  mJobId(++nsfw->mNextJobId),
  mWatcher(Napi::Persistent(nsfw->Value()))
{}

Napi::Promise NSFW::Job::RunJob() {
  mNSFW->mJobs.push_back(this);
  if (mNSFW->mJobs.size() == 1) {
    this->Queue();
  }
  return mDeferred.Promise();
}

void NSFW::Job::OnWorkComplete(Napi::Env env, napi_status status) {
  // Queue only the next job, so call order never depends on thread-pool scheduling.
  mNSFW->mJobs.pop_front();
  if (!mNSFW->mClosing && !mNSFW->mJobs.empty()) {
    mNSFW->mJobs.front()->Queue();
  }
  Napi::AsyncWorker::OnWorkComplete(env, status);
}

void NSFW::Job::OnError(const Napi::Error &error) {
  mDeferred.Reject(error.Value());
}

NSFW::StartWorker::StartWorker(Napi::Env env, NSFW *nsfw):
  Job(env, nsfw),
  mStatus(JOB_NOT_EXECUTED_YET),
  mRunId(++nsfw->mNextRunId)
{
  // One pair per run, created here because it needs the main thread. They keep the event loop alive until the
  // delivery thread releases them when the run ends.
  Napi::Object self = nsfw->Value();
  mEventCallback = EventCallback::New(env, self.Get(EVENT_CALLBACK_KEY).As<Napi::Function>(), "nsfw", 0, 1);
  try {
    uint64_t runId = mRunId;
    mRunCallback = RunCallback::New(
      env, self.Get(ERROR_CALLBACK_KEY).As<Napi::Function>(), "nsfw", 0, 1, nullptr,
      [nsfw, runId](Napi::Env, void *, std::nullptr_t *) {
        nsfw->stopRun(runId);
        nsfw->resolveRetiredUpdates();
        nsfw->Unref();
      }
    );
  } catch (...) {
    mEventCallback.Release();
    throw;
  }

  // Queued error delivery and its finalizer can outlive stop(). Keep the watcher alive until both have finished.
  mNSFW->Ref();
}

NSFW::StartWorker::~StartWorker() {
  // Not handed to a run: the watcher did not start.
  if (mStatus != STARTED) {
    mRunCallback.Release();
    mEventCallback.Release();
  }
}

void NSFW::StartWorker::Execute() {
  std::lock_guard<std::mutex> lock(mNSFW->mRunLock);

  if (mNSFW->mRun) {
    mStatus = ALREADY_RUNNING;
    return;
  }

  std::vector<std::string> excludedPaths;
  FilterOptions filterOptions;
  {
    std::lock_guard<std::mutex> excludedPathsLock(mNSFW->mExcludedPathsLock);
    excludedPaths = mNSFW->mExcludedPaths;
    filterOptions = mNSFW->mFilterOptions;
  }

  try {
    mNSFW->mQueue->clear();
    // What the last run lost is told by its own error, or not at all once it was stopped.
    mNSFW->mQueue->resetOverflow();
    std::unique_ptr<NativeInterface> nativeInterface(
      new NativeInterface(mNSFW->mPath, excludedPaths, filterOptions, mNSFW->mRecursive, mNSFW->mFollowFileSymlinks,
        mNSFW->mQueue, mNSFW->mSharedInotify)
    );
    if (!nativeInterface->isWatching()) {
      mStatus = COULD_NOT_START;
      return;
    }

    mNSFW->mRun.reset(new Run(
      std::move(nativeInterface),
      mNSFW->mQueue,
      mNSFW->mDebounceMS,
      mEventCallback,
      mRunCallback,
      mNSFW,
      mRunId
    ));
    mNSFW->mRunId = mRunId;
  } catch (const std::exception &) {
    mStatus = COULD_NOT_START;
    return;
  }
  // Only now does the run own this start()'s callbacks; until here ~StartWorker releases them.
  mStatus = STARTED;
}

void NSFW::StartWorker::OnOK() {
  auto env = Env();
  switch (mStatus) {
    case ALREADY_RUNNING:
      mDeferred.Reject(Napi::Error::New(env, "This NSFW cannot be started, because it is already running.").Value());
      break;

    case COULD_NOT_START:
      mDeferred.Reject(Napi::Error::New(env, "NSFW was unable to start watching that directory.").Value());
      break;

    case STARTED:
      mDeferred.Resolve(env.Undefined());
      break;

    default:
      mDeferred.Reject(Napi::Error::New(
        env,
        "Execute did not run, but OnOK fired. This should never have happened."
      ).Value());
  }
}

Napi::Value NSFW::Start(const Napi::CallbackInfo &info) {
  return (new StartWorker(info.Env(), this))->RunJob();
}

NSFW::StopWorker::StopWorker(Napi::Env env, NSFW *nsfw):
  Job(env, nsfw),
  mDidStopWatching(false)
{}

void NSFW::StopWorker::Execute() {
  // Of several concurrent stop() calls only the one that takes the run stops the watcher; the others reject.
  mDidStopWatching = mNSFW->stopRun();
}

void NSFW::StopWorker::OnOK() {
  mNSFW->resolveRetiredUpdates();
  if (mDidStopWatching) {
    mDeferred.Resolve(Env().Undefined());
  } else {
    mDeferred.Reject(Napi::Error::New(Env(), "This NSFW cannot be stopped, because it is not running.").Value());
  }
}

Napi::Value NSFW::Stop(const Napi::CallbackInfo &info) {
  auto worker = new StopWorker(info.Env(), this);
  mStopThroughJobId = mNextJobId;
  return worker->RunJob();
}

NSFW::PauseWorker::PauseWorker(Napi::Env env, NSFW *nsfw):
  Job(env, nsfw),
  mDidPauseEvents(false)
{}

void NSFW::PauseWorker::Execute() {
  mDidPauseEvents = true;
  mNSFW->pauseQueue();
}

void NSFW::PauseWorker::OnOK() {
  if (mDidPauseEvents) {
    mDeferred.Resolve(Env().Undefined());
  } else {
    mDeferred.Reject(Napi::Error::New(Env(), "This NSFW could not be paused.").Value());
  }
}

Napi::Value NSFW::Pause(const Napi::CallbackInfo &info) {
  return (new PauseWorker(info.Env(), this))->RunJob();
}

NSFW::ResumeWorker::ResumeWorker(Napi::Env env, NSFW *nsfw):
  Job(env, nsfw),
  mDidResumeEvents(false)
{}

void NSFW::ResumeWorker::Execute() {
  mDidResumeEvents = true;
  mNSFW->resumeQueue();
}

void NSFW::ResumeWorker::OnOK() {
  if (mDidResumeEvents) {
    mDeferred.Resolve(Env().Undefined());
  } else {
    mDeferred.Reject(Napi::Error::New(Env(), "This NSFW could not be resumed.").Value());
  }
}

Napi::Value NSFW::Resume(const Napi::CallbackInfo &info) {
  return (new ResumeWorker(info.Env(), this))->RunJob();
}

NSFW::GetExcludedPathsWorker::GetExcludedPathsWorker(Napi::Env env, NSFW *nsfw):
  Job(env, nsfw),
  mDidGetExcludedPaths(false)
{}

void NSFW::GetExcludedPathsWorker::Execute() {
  mDidGetExcludedPaths = true;
}

void NSFW::GetExcludedPathsWorker::OnOK() {
  if (mDidGetExcludedPaths) {
    mDeferred.Resolve(mNSFW->ExcludedPaths());
  } else {
    mDeferred.Reject(Napi::Error::New(Env(), "Excluded Paths cannot be obtained.").Value());
  }
}

Napi::Value NSFW::GetExcludedPaths(const Napi::CallbackInfo &info) {
  return (new GetExcludedPathsWorker(info.Env(), this))->RunJob();
}

NSFW::UpdateExcludedPathsWorker::UpdateExcludedPathsWorker(Napi::Env env, const Napi::CallbackInfo &info, NSFW *nsfw):
  Job(info.Env(), nsfw),
  mDidUpdatetExcludedPaths(false)
{
  if (info.Length() < 1 || !info[0].IsArray()) {
    throw Napi::TypeError::New(env, "Must pass an array of string to updateExcludedPaths.");
  }

  mExcludedPaths = toStrings(env, info[0].As<Napi::Array>(), "excludedPaths elements must be strings.");
  // Stored here, on the main thread, so updates apply in call order; Execute only forwards them to a running watcher.
  std::lock_guard<std::mutex> lock(mNSFW->mExcludedPathsLock);
  mNSFW->mExcludedPaths = mExcludedPaths;
}

void NSFW::UpdateExcludedPathsWorker::Execute() {
  std::unique_lock<std::mutex> lock(mNSFW->mRunLock);
  auto yieldToStop = [this]() {
    if (mNSFW->mStopThroughJobId <= mJobId) return false;
    mYieldedToStop = true;
    mDidUpdatetExcludedPaths = true;
    return true;
  };
  // A stopped watcher only keeps them for its next start().
  while (mNSFW->mRun) {
    // The latest list, which can already be a later call's: each call stores its list when it is made, before the
    // jobs queued ahead of it execute, so an earlier job must not apply its own older list.
    std::vector<std::string> excludedPaths;
    {
      std::lock_guard<std::mutex> excludedPathsLock(mNSFW->mExcludedPathsLock);
      excludedPaths = mNSFW->mExcludedPaths;
    }
    mWaitingRunId = mNSFW->mRunId;
    auto completion = mNSFW->mRun->updateExcludedPaths(excludedPaths);
    lock.unlock();
    if (!completion.valid()) break;
    while (completion.wait_for(std::chrono::milliseconds(10)) != std::future_status::ready) {
      if (yieldToStop()) return;
    }
    if (completion.get()) break;
    if (yieldToStop()) return;
    lock.lock();
  }
  mDidUpdatetExcludedPaths = true;
}

void NSFW::UpdateExcludedPathsWorker::OnOK() {
  if (mYieldedToStop) {
    mNSFW->mPendingUpdates.push_back({ mWaitingRunId, mDeferred, std::move(mExcludedPaths) });
    mNSFW->resolveRetiredUpdates();
  } else if (mDidUpdatetExcludedPaths) {
    // What this call set, even if a later call has already replaced it.
    mDeferred.Resolve(toJsArray(Env(), mExcludedPaths));
  } else {
    mDeferred.Reject(Napi::Error::New(Env(), "Excluded Paths cannot be obtained.").Value());
  }
}

Napi::Value NSFW::UpdateExcludedPaths(const Napi::CallbackInfo &info) {
  return (new UpdateExcludedPathsWorker(info.Env(), info, this))->RunJob();
}

NSFW::GetExcludedPatternsWorker::GetExcludedPatternsWorker(Napi::Env env, NSFW *nsfw): Job(env, nsfw) {}

void NSFW::GetExcludedPatternsWorker::OnOK() {
  mDeferred.Resolve(mNSFW->ExcludedPatterns());
}

Napi::Value NSFW::GetExcludedPatterns(const Napi::CallbackInfo &info) {
  return (new GetExcludedPatternsWorker(info.Env(), this))->RunJob();
}

NSFW::UpdateExcludedPatternsWorker::UpdateExcludedPatternsWorker(Napi::Env env, const Napi::CallbackInfo &info,
  NSFW *nsfw): Job(info.Env(), nsfw) {
  if (info.Length() < 1 || !info[0].IsArray()) {
    throw Napi::TypeError::New(env, "Must pass an array of string to updateExcludedPatterns.");
  }

  mExcludedPatterns = toStrings(env, info[0].As<Napi::Array>(), "excludedPatterns elements must be strings.");
  // Stored on the main thread, like the excluded paths, so updates apply in call order.
  std::lock_guard<std::mutex> lock(mNSFW->mExcludedPathsLock);
  mNSFW->mFilterOptions.excludedPatterns = mExcludedPatterns;
}

void NSFW::UpdateExcludedPatternsWorker::Execute() {
  std::lock_guard<std::mutex> lock(mNSFW->mRunLock);
  // A stopped watcher only keeps them for its next start().
  if (!mNSFW->mRun) {
    return;
  }
  // The latest patterns, which can already be a later call's, see UpdateExcludedPathsWorker::Execute(). Applied at
  // once: nothing waits for scans, unlike a removed excluded path.
  std::vector<std::string> excludedPatterns;
  {
    std::lock_guard<std::mutex> excludedPathsLock(mNSFW->mExcludedPathsLock);
    excludedPatterns = mNSFW->mFilterOptions.excludedPatterns;
  }
  mNSFW->mRun->updateExcludedPatterns(excludedPatterns);
}

void NSFW::UpdateExcludedPatternsWorker::OnOK() {
  mDeferred.Resolve(toJsArray(Env(), mExcludedPatterns));
}

Napi::Value NSFW::UpdateExcludedPatterns(const Napi::CallbackInfo &info) {
  return (new UpdateExcludedPatternsWorker(info.Env(), info, this))->RunJob();
}

void NSFW::ReloadGitignoreWorker::Execute() {
  if (!mNSFW->mRecursive || !mNSFW->mFilterOptions.respectGitignore) {
    SetError("Reloading Git ignore rules requires a directory watcher with respectGitignore enabled");
    return;
  }
  std::lock_guard<std::mutex> lock(mNSFW->mRunLock);
  if (!mNSFW->mRun || mNSFW->mStopThroughJobId > mJobId) {
    SetError(RELOAD_STOPPED.message);
    return;
  }
  const WatchError error = mNSFW->mRun->reloadGitignore(mDeferred, mJobId);
  if (!error.message.empty()) SetError(error.message);
}

Napi::Value NSFW::ReloadGitignore(const Napi::CallbackInfo &info) {
  return (new ReloadGitignoreWorker(info.Env(), this))->RunJob();
}

// A stop can run before the yielding update's OnOK. Retirement is remembered by run, so its
// promise can settle on the main thread even if a later run has already started.
void NSFW::resolveRetiredUpdates() {
  if (mClosing) return;
  for (auto i = mPendingUpdates.begin(); i != mPendingUpdates.end();) {
    if (i->runId <= mRetiredRunId) {
      i->deferred.Resolve(toJsArray(Env(), i->paths));
      i = mPendingUpdates.erase(i);
    } else {
      ++i;
    }
  }
}

void NSFW::pauseQueue() {
  mQueue->pause();
}

void NSFW::resumeQueue() {
  mQueue->resume();
}

Napi::Value NSFW::ExcludedPaths() {
  std::lock_guard<std::mutex> lock(mExcludedPathsLock);
  return toJsArray(Env(), mExcludedPaths);
}

Napi::Value NSFW::ExcludedPatterns() {
  std::lock_guard<std::mutex> lock(mExcludedPathsLock);
  return toJsArray(Env(), mFilterOptions.excludedPatterns);
}

#ifdef NSFW_TEST_FAULTS_1
static Napi::Value ReadBufferBytes(const Napi::CallbackInfo &info) {
  return Napi::Number::New(info.Env(), static_cast<double>(Watcher::testBufferBytes()));
}

static Napi::Value IsLocalGitignorePath(const Napi::CallbackInfo &info) {
  return Napi::Boolean::New(info.Env(), isLocalGitignorePath(
    filterpaths::toGeneric(info[0].As<Napi::String>().Utf8Value()),
    filterpaths::toGeneric(info[1].As<Napi::String>().Utf8Value())));
}
#endif

#if defined(NSFW_TEST_SLOW_1) && (defined(__linux__) || defined(__FreeBSD__))
// Lets js/spec/slow/inotify-dispatch-spec.js replay on an InotifyDispatch what the kernel can't be made to do, such as
// giving a watch the descriptor of one just removed. Takes the operations to run in order, each an array of a name
// and its arguments, then the first and the last descriptor the dispatch gives for a watch a subscriber didn't add;
// returns what each operation returned.
static Napi::Value RunInotifyDispatch(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();
  const auto integer = [env](Napi::Value value, int64_t minimum, int64_t maximum) {
    const double n = value.IsNumber() ? value.As<Napi::Number>().DoubleValue() : NAN;
    if (!(n >= minimum && n <= maximum) || std::floor(n) != n) {
      throw Napi::RangeError::New(env, "Invalid inotify replay argument");
    }
    return static_cast<int64_t>(n);
  };
  if (!info[0].IsArray()) throw Napi::TypeError::New(env, "Expected inotify replay operations");
  const auto operations = info[0].As<Napi::Array>();
  const int first = static_cast<int>(integer(info[1], 1, INT_MAX));
  InotifyDispatch dispatch(first, static_cast<int>(integer(info[2], first, INT_MAX)));
  Napi::Array results = Napi::Array::New(env, operations.Length());
  for (uint32_t i = 0; i < operations.Length(); ++i) {
    if (!operations.Get(i).IsArray()) throw Napi::TypeError::New(env, "Expected an inotify replay operation");
    const Napi::Array operation = operations.Get(i).As<Napi::Array>();
    const std::string name = operation.Get(0u).As<Napi::String>().Utf8Value();
    const auto argument = [&](uint32_t index) { return integer(operation.Get(index), 0, UINT32_MAX); };
    // The first argument of the operations on a subscriber, and on a kernel watch.
    const auto subscriber = [&]() {
      const auto id = static_cast<InotifyDispatch::Subscriber>(argument(1));
      if (!dispatch.hasSubscriber(id)) throw Napi::RangeError::New(env, "Unknown inotify replay subscriber");
      return id;
    };
    const auto kernelDescriptor = [&](uint32_t index) {
      return static_cast<int>(integer(operation.Get(index), INT_MIN, INT_MAX));
    };
    Napi::Value result = env.Null();
    if (name == "subscribe") {
      result = Napi::Number::New(env, dispatch.subscribe());
    } else if (name == "unsubscribe") {
      dispatch.unsubscribe(subscriber());
    } else if (name == "add") {
      const int wd = kernelDescriptor(2);
      if (wd == -1) throw Napi::RangeError::New(env, "Invalid kernel watch descriptor");
      result = Napi::Number::New(env, dispatch.add(subscriber(), wd, static_cast<uint32_t>(argument(3))));
    } else if (name == "remove") {
      const InotifyDispatch::Removal removal = dispatch.remove(subscriber(), static_cast<int>(argument(2)));
      if (removal.kernelDescriptor != -1) {
        Napi::Object removed = Napi::Object::New(env);
        removed.Set("kernelDescriptor", removal.kernelDescriptor);
        removed.Set("last", removal.last);
        result = removed;
      }
    } else if (name == "removalQueued") {
      dispatch.removalQueued(kernelDescriptor(1));
    } else if (name == "route") {
      std::vector<InotifyDispatch::Delivery> deliveries;
      dispatch.route(kernelDescriptor(1), static_cast<uint32_t>(argument(2)), deliveries);
      Napi::Array routed = Napi::Array::New(env, deliveries.size());
      for (uint32_t delivery = 0; delivery < deliveries.size(); ++delivery) {
        Napi::Array pair = Napi::Array::New(env, 2);
        pair.Set(0u, deliveries[delivery].subscriber);
        pair.Set(1u, deliveries[delivery].descriptor);
        routed.Set(delivery, pair);
      }
      result = routed;
    } else if (name == "leave") {
      std::vector<int> unwatched;
      const bool more = dispatch.leave(subscriber(), static_cast<size_t>(argument(2)), unwatched);
      Napi::Array released = Napi::Array::New(env, unwatched.size());
      for (uint32_t watch = 0; watch < unwatched.size(); ++watch) {
        released.Set(watch, unwatched[watch]);
      }
      Napi::Object left = Napi::Object::New(env);
      left.Set("more", more);
      left.Set("unwatched", released);
      result = left;
    } else if (name == "subscribers") {
      result = Napi::Number::New(env, static_cast<double>(dispatch.subscribers()));
    } else {
      throw Napi::Error::New(env, "Unknown operation: " + name);
    }
    results.Set(i, result);
  }
  return results;
}
#endif

Napi::Value NSFW::InstanceCount(const Napi::CallbackInfo &info) {
  return Napi::Number::New(info.Env(), instanceCount);
}

Napi::Value NSFW::LiveDeliveryCount(const Napi::CallbackInfo &info) {
  return Napi::Number::New(info.Env(), static_cast<double>(liveDeliveries.load()));
}

Napi::Object NSFW::Init(Napi::Env env, Napi::Object exports) {
  gcEnabled = ((Napi::Value)env.Global()["gc"]).IsFunction();

  Napi::Function nsfwConstructor = DefineClass(env, "NSFW", {
    InstanceMethod("start", &NSFW::Start),
    InstanceMethod("stop", &NSFW::Stop),
    InstanceMethod("pause", &NSFW::Pause),
    InstanceMethod("resume", &NSFW::Resume),
    InstanceMethod("getExcludedPaths", &NSFW::GetExcludedPaths),
    InstanceMethod("updateExcludedPaths", &NSFW::UpdateExcludedPaths),
    InstanceMethod("getExcludedPatterns", &NSFW::GetExcludedPatterns),
    InstanceMethod("updateExcludedPatterns", &NSFW::UpdateExcludedPatterns),
    InstanceMethod("reloadGitignore", &NSFW::ReloadGitignore)
  });

  if (gcEnabled) {
    nsfwConstructor.DefineProperty(Napi::PropertyDescriptor::Function(
      "getAllocatedInstanceCount",
      &NSFW::InstanceCount,
      napi_static
    ));
    nsfwConstructor.DefineProperty(Napi::PropertyDescriptor::Function(
      "getLiveDeliveryCount",
      &NSFW::LiveDeliveryCount,
      napi_static
    ));
    nsfwConstructor.DefineProperty(Napi::PropertyDescriptor::Function(
      "getQueuedErrorCount",
      [](const Napi::CallbackInfo &info) {
        return Napi::Number::New(info.Env(), static_cast<double>(queuedErrors.load(std::memory_order_relaxed)));
      },
      napi_static
    ));
  }

  #ifdef NSFW_TEST_SLOW_1
    nsfwConstructor.DefineProperty(Napi::PropertyDescriptor::Value(
      "NSFW_TEST_SLOW",
      Napi::Boolean::New(env, true)
    ));
    #if defined(__linux__) || defined(__FreeBSD__)
      nsfwConstructor.DefineProperty(Napi::PropertyDescriptor::Function(
        "runInotifyDispatch",
        &RunInotifyDispatch,
        napi_static
      ));
    #endif
  #endif

  #ifdef NSFW_TEST_FAULTS_1
    nsfwConstructor.DefineProperty(Napi::PropertyDescriptor::Value(
      "NSFW_TEST_FAULTS",
      Napi::Boolean::New(env, true)
    ));
    nsfwConstructor.DefineProperty(Napi::PropertyDescriptor::Function(
      "getReadBufferBytes",
      &ReadBufferBytes,
      napi_static
    ));
    nsfwConstructor.DefineProperty(Napi::PropertyDescriptor::Function(
      "isLocalGitignorePath",
      &IsLocalGitignorePath,
      napi_static
    ));
  #endif

  return nsfwConstructor;
}

static Napi::Object Init(Napi::Env env, Napi::Object exports) {
  return NSFW::Init(env, exports);
}

NODE_API_MODULE(nsfw, Init)
