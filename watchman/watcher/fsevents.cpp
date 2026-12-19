/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "watchman/watchman_cmd.h" // @donotremove

#if HAVE_FSEVENTS

#include <folly/ScopeGuard.h>
#include <folly/String.h>
#include <folly/Synchronized.h>
#include <condition_variable>
#include <iterator>
#include <mutex>

#include "watchman/Client.h"
#include "watchman/FlagMap.h"
#include "watchman/InMemoryView.h"
#include "watchman/LogConfig.h"
#include "watchman/fs/Pipe.h"
#include "watchman/watcher/WatcherRegistry.h"

#include "watchman/watcher/fsevents.h"

#include <vector>

#include "watchman/root/Root.h"
#include "watchman/telemetry/LogEvent.h"
#include "watchman/telemetry/WatchmanStructuredLogger.h"

namespace watchman {

namespace {

// The FSEventStreamSetExclusionPaths API has a limit of 8 items.
// If that limit is exceeded, it will fail.
constexpr inline size_t kMaxExclusions = 8;

// Journal replays in a row that may lose sync before one catches up. A replay
// floods the stream with old events, so a watcher that dropped events once can
// drop them again during the replay; after this many tries a crawl is cheaper.
constexpr inline int kMaxResyncAttempts = 3;

// How long a cookie sync must wait without any event before the stream counts
// as silent. Shorter sync timeouts cannot tell a silent stream from a slow
// fseventsd, and replacing a healthy stream costs a recrawl.
constexpr inline std::chrono::seconds kMinSilenceBeforeReplacing{5};

struct CFDeleter {
  void operator()(CFTypeRef ref) {
    CFRelease(ref);
  }
};

template <typename T>
using unique_ref = std::unique_ptr<std::remove_pointer_t<T>, CFDeleter>;

} // namespace

struct FSEventsStream {
  FSEventStreamRef stream{nullptr};
  // Weak: the root owns this stream through its view and watcher. The
  // FSEventsThread holds a strong reference while callbacks can run.
  std::weak_ptr<Root> root;
  FSEventsWatcher* watcher;
  // The newest event delivered intact, or 0 if there is none. A stream that
  // replays the journal starts at its resync point, so losing sync again
  // before it delivers anything resumes there instead of at event 0, which
  // would replay fseventsd's entire journal.
  FSEventStreamEventId last_good{0};
  FSEventStreamEventId since{0};
  // Journal replays in a row, ending with this stream, that lost sync before
  // catching up.
  int resync_attempt{0};
  bool lost_sync{false};
  bool inject_drop{false};
  bool event_id_wrapped{false};
  unique_ref<CFUUIDRef> uuid;

  FSEventsStream(
      const std::shared_ptr<Root>& root,
      FSEventsWatcher* watcher,
      FSEventStreamEventId since)
      : root{root},
        watcher{watcher},
        last_good{since == kFSEventStreamEventIdSinceNow ? 0 : since},
        since{since} {}
  ~FSEventsStream();
};

FSEventsStream::~FSEventsStream() {
  if (stream) {
    FSEventStreamStop(stream);
    FSEventStreamInvalidate(stream);
    FSEventStreamRelease(stream);
  }
}

// Gives up on resyncing from the journal and crawls the root instead. The
// stream stays in use: events after the drop are still good, and the crawl
// covers what was lost. Leaving lost_sync set would make it ignore every
// later event, because a lost stream waits for a replacement that will never
// come.
static void recrawlInsteadOfResync(
    FSEventsStream* stream,
    const std::shared_ptr<Root>& root,
    const char* why) {
  stream->lost_sync = false;
  stream->resync_attempt = 0;
  root->scheduleRecrawl(why);
}

static const flag_map kflags[] = {
    {kFSEventStreamEventFlagMustScanSubDirs, "MustScanSubDirs"},
    {kFSEventStreamEventFlagUserDropped, "UserDropped"},
    {kFSEventStreamEventFlagKernelDropped, "KernelDropped"},
    {kFSEventStreamEventFlagEventIdsWrapped, "EventIdsWrapped"},
    {kFSEventStreamEventFlagHistoryDone, "HistoryDone"},
    {kFSEventStreamEventFlagRootChanged, "RootChanged"},
    {kFSEventStreamEventFlagMount, "Mount"},
    {kFSEventStreamEventFlagUnmount, "Unmount"},
    {kFSEventStreamEventFlagItemCreated, "ItemCreated"},
    {kFSEventStreamEventFlagItemRemoved, "ItemRemoved"},
    {kFSEventStreamEventFlagItemInodeMetaMod, "InodeMetaMod"},
    {kFSEventStreamEventFlagItemRenamed, "ItemRenamed"},
    {kFSEventStreamEventFlagItemModified, "ItemModified"},
    {kFSEventStreamEventFlagItemFinderInfoMod, "FinderInfoMod"},
    {kFSEventStreamEventFlagItemChangeOwner, "ItemChangeOwner"},
    {kFSEventStreamEventFlagItemXattrMod, "ItemXattrMod"},
    {kFSEventStreamEventFlagItemIsFile, "ItemIsFile"},
    {kFSEventStreamEventFlagItemIsDir, "ItemIsDir"},
    {kFSEventStreamEventFlagItemIsSymlink, "ItemIsSymlink"},
    {0, nullptr},
};

struct FSEventsLogEntry {
  // 60 should cover many filenames.
  static constexpr size_t kNameLength = 60;

  FSEventsLogEntry() = default;

  explicit FSEventsLogEntry(uint32_t flags, const char* name) noexcept {
    this->flags = flags;
    auto piece = w_string_piece{name}; // Evaluate strlen here.
    storeTruncatedTail(this->name, piece);
  }

  json_ref asJsonValue() {
    size_t length = strnlen(name, kNameLength);
    auto namePiece = w_string_piece{name, length};

    return json_object({
        {"flags", json_integer(flags)},
        {"name", typed_string_to_json(namePiece.asWString())},
    });
  }

  uint32_t flags;
  char name[kNameLength];
};
static_assert(64 == sizeof(FSEventsLogEntry));

std::shared_ptr<FSEventsWatcher> watcherFromRoot(
    const std::shared_ptr<Root>& root) {
  auto view = std::dynamic_pointer_cast<watchman::InMemoryView>(root->view());
  if (!view) {
    return nullptr;
  }

  return std::dynamic_pointer_cast<FSEventsWatcher>(view->getWatcher());
}

/** Generate a perf event for the drop */
static void log_drop_event(const std::shared_ptr<Root>& root, bool isKernel) {
  auto root_metadata = root->getRootMetadata();
  Dropped dropped;
  dropped.root = root_metadata.root_path.string();
  dropped.recrawl = root_metadata.recrawl_count;
  dropped.case_sensitive = root_metadata.case_sensitive;
  dropped.watcher = root_metadata.watcher.string();
  dropped.isKernel = isKernel;
  getLogger()->logEvent(dropped);

  PerfSample sample(isKernel ? "KernelDropped" : "UserDropped");
  sample.add_root_metadata(root_metadata);
  sample.finish();
  sample.force_log();
  sample.log();
}

void FSEventsWatcher::fse_callback(
    ConstFSEventStreamRef,
    void* clientCallBackInfo,
    size_t numEvents,
    void* eventPaths,
    const FSEventStreamEventFlags eventFlags[],
    const FSEventStreamEventId eventIds[]) {
  size_t i;
  auto paths = reinterpret_cast<char**>(eventPaths);
  auto stream = reinterpret_cast<FSEventsStream*>(clientCallBackInfo);
  auto root = stream->root.lock();
  if (!root) {
    return;
  }
  std::vector<watchman_fsevent> items;
  auto watcher = stream->watcher;

  watcher->streamActiveAt_.store(
      std::chrono::steady_clock::now().time_since_epoch().count(),
      std::memory_order_release);
  stream->watcher->totalEventsSeen_.fetch_add(
      numEvents, std::memory_order_relaxed);
  if (stream->watcher->ringBuffer_) {
    for (i = 0; i < numEvents; i++) {
      uint32_t flags = eventFlags[i];
      const char* path = paths[i];
      stream->watcher->ringBuffer_->write(FSEventsLogEntry{flags, path});
    }
  }

  if (!stream->lost_sync) {
    // This is to facilitate testing via debug-fsevents-inject-drop.
    if (stream->inject_drop) {
      // Fires once: a stream that falls back to a recrawl stays in use.
      stream->inject_drop = false;
      stream->lost_sync = true;
      log_drop_event(root, false);
      goto do_resync;
    }

    // Pre-scan to test whether we lost sync.  The intent is to be able to skip
    // processing the events from the point at which we lost sync, so we have
    // to check this before we start allocating events for the consumer.
    for (i = 0; i < numEvents; i++) {
      if ((eventFlags[i] &
           (kFSEventStreamEventFlagUserDropped |
            kFSEventStreamEventFlagKernelDropped)) != 0) {
        // The code below either replaces this stream with one that has
        // lost_sync cleared, or clears it here and recrawls.
        stream->lost_sync = true;

        log_drop_event(
            root, eventFlags[i] & kFSEventStreamEventFlagKernelDropped);

        if (watcher->attemptResyncOnDrop_) {
        // fseventsd has a reliable journal so we can attempt to resync.
        do_resync:
          if (stream->event_id_wrapped) {
            logf(
                ERR,
                "fsevents lost sync and the event_ids wrapped, so "
                "we have no choice but to do a full recrawl\n");
            recrawlInsteadOfResync(
                stream, root, "fsevents lost sync and the event ids wrapped");
            goto propagate;
          }

          if (stream->last_good == 0 ||
              stream->resync_attempt >= kMaxResyncAttempts) {
            // Resyncing from event 0 makes fseventsd replay its entire
            // journal, which can keep it busy for many minutes, and a replay
            // that keeps losing sync never catches up. Crawling this root is
            // cheaper than either.
            logf(
                ERR,
                "fsevents lost sync {}, falling back to a regular recrawl\n",
                stream->last_good == 0
                    ? std::string("before delivering any event")
                    : fmt::format(
                          "during {} journal replays in a row",
                          stream->resync_attempt));
            recrawlInsteadOfResync(
                stream,
                root,
                "fsevents lost sync and could not resync from the journal");
            goto propagate;
          }

          if (watcher->stream_.get() == stream) {
            // We are the active stream for this watch which means that it
            // is safe for us to proceed with changing watcher->stream.
            // Attempt to set up a new stream to resync from the last-good
            // event.  If successful, that will replace the current stream.
            // If we fail, we recrawl instead.
            std::optional<w_string> failure_reason;
            auto replacement = fse_stream_make(
                root, watcher, stream->last_good, failure_reason);

            if (!replacement) {
              logf(
                  ERR,
                  "Failed to rebuild fsevent stream ({}) while trying to "
                  "resync, falling back to a regular recrawl\n",
                  failure_reason ? *failure_reason : w_string{});
              recrawlInsteadOfResync(
                  stream, root, "fsevents could not rebuild its stream");
              goto propagate;
            }

            replacement->resync_attempt = stream->resync_attempt + 1;
            if (watcher->injectDropsAfterResync_.load() > 0) {
              --watcher->injectDropsAfterResync_;
              replacement->inject_drop = true;
            }

            if (!FSEventStreamStart(replacement->stream)) {
              logf(
                  ERR,
                  "FSEventStreamStart failed while trying to "
                  "resync, falling back to a regular recrawl\n");
              recrawlInsteadOfResync(
                  stream, root, "fsevents could not start its stream");
              goto propagate;
            }

            logf(
                ERR,
                "Lost sync, so resync from last_good event {} "
                "(replay {} of at most {})\n",
                stream->last_good,
                replacement->resync_attempt,
                kMaxResyncAttempts);

            // mark the replacement as the winner
            std::swap(watcher->stream_, replacement);

            // And we're done.
            return;
          }
        }
        break;
      }
    }
  } else if (watcher->attemptResyncOnDrop_) {
    // This stream has already lost sync and our policy is to resync
    // for ourselves.  This is most likely a spurious callback triggered
    // after we'd taken action above.  We just ignore further events
    // on this particular stream and let the other stuff kick in.
    return;
  }

propagate:

  items.reserve(numEvents);
  for (i = 0; i < numEvents; i++) {
    const char* path = paths[i];

    if (eventFlags[i] & kFSEventStreamEventFlagHistoryDone) {
      // The docs say to ignore this event; it's just a marker informing
      // us that a resync completed.  Take this opportunity to log how
      // many events were replayed to catch up.
      logf(
          ERR,
          "Historical resync completed at event id {} (caught "
          "up on {} events)\n",
          eventIds[i],
          eventIds[i] - stream->since);
      stream->resync_attempt = 0;
      continue;
    }

    if (eventFlags[i] & kFSEventStreamEventFlagEventIdsWrapped) {
      stream->event_id_wrapped = true;
    }

    uint32_t len = strlen(path);
    while (path[len - 1] == '/') {
      len--;
    }

    if (root->ignore.isIgnored(path, len)) {
      continue;
    }

    items.emplace_back(w_string(path, len), eventFlags[i]);
    if (!stream->lost_sync) {
      stream->last_good = eventIds[i];
    }
  }

  if (!items.empty()) {
    auto wlock = watcher->items_.lock();
    wlock->items.push_back(std::move(items));
    watcher->fseCond_.notify_one();
  }
}

static void fse_pipe_callback(CFFileDescriptorRef, CFOptionFlags, void*) {
  logf(DBG, "pipe signalled\n");
  CFRunLoopStop(CFRunLoopGetCurrent());
}

std::unique_ptr<FSEventsStream> FSEventsWatcher::fse_stream_make(
    const std::shared_ptr<Root>& root,
    FSEventsWatcher* watcher,
    FSEventStreamEventId since,
    std::optional<w_string>& failure_reason) {
  auto ctx = FSEventStreamContext();
  unique_ref<CFMutableArrayRef> parray;
  unique_ref<CFStringRef> cpath;
  double latency;
  FSEventStreamCreateFlags flags;
  w_string path;

  auto fse_stream = std::make_unique<FSEventsStream>(root, watcher, since);

  // Each device has an optional journal maintained by fseventsd that keeps
  // track of the change events.  The journal may not be available if the
  // filesystem was mounted read-only.  The journal has an associated UUID
  // to track the version of the data.  In some cases the journal can become
  // invalidated and it will have a new UUID generated.  This can happen
  // if the EventId rolls over.
  // We need to lookup up the UUID for the associated path and use that to
  // help decide whether we can use a value of `since` other than SinceNow.
  struct stat st;
  if (stat(root->root_path.c_str(), &st)) {
    failure_reason = w_string::build(
        "failed to stat(",
        root->root_path,
        "): ",
        folly::errnoStr(errno),
        "\n");
    return nullptr;
  }

  // Obtain the UUID for the device associated with the root
  fse_stream->uuid =
      unique_ref<CFUUIDRef>{FSEventsCopyUUIDForDevice(st.st_dev)};
  if (since != kFSEventStreamEventIdSinceNow) {
    CFUUIDBytes a, b;

    if (!fse_stream->uuid) {
      // If there is no UUID available and we want to use an event offset,
      // we fail: a nullptr UUID means that the journal is not available.
      failure_reason = w_string::build(
          "fsevents journal is not available for dev_t=", st.st_dev, "\n");
      return nullptr;
    }
    // Compare the UUID with that of the current stream
    if (!watcher->stream_->uuid) {
      failure_reason = w_string(
          "fsevents journal was not available for prior stream",
          W_STRING_UNICODE);
      return nullptr;
    }

    a = CFUUIDGetUUIDBytes(fse_stream->uuid.get());
    b = CFUUIDGetUUIDBytes(watcher->stream_->uuid.get());

    if (memcmp(&a, &b, sizeof(a)) != 0) {
      failure_reason =
          w_string("fsevents journal UUID is different", W_STRING_UNICODE);
      return nullptr;
    }
  }

  ctx.info = fse_stream.get();

  parray.reset(CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks));
  if (!parray) {
    failure_reason = w_string("CFArrayCreateMutable failed", W_STRING_UNICODE);
    return nullptr;
  }

  if (auto subdir = watcher->subdir) {
    path = *subdir;
  } else {
    path = root->root_path;
  }

  cpath.reset(CFStringCreateWithBytes(
      nullptr,
      (const UInt8*)path.data(),
      path.size(),
      kCFStringEncodingUTF8,
      false));
  if (!cpath) {
    failure_reason =
        w_string("CFStringCreateWithBytes failed", W_STRING_UNICODE);
    return nullptr;
  }

  CFArrayAppendValue(parray.get(), cpath.get());

  latency = root->config.getDouble("fsevents_latency", 0.01),
  logf(
      DBG,
      "FSEventStreamCreate for path {} with latency {} seconds\n",
      path,
      latency);

  flags = kFSEventStreamCreateFlagNoDefer | kFSEventStreamCreateFlagWatchRoot;
  if (watcher->hasFileWatching_) {
    flags |= kFSEventStreamCreateFlagFileEvents;
  }
  fse_stream->stream = FSEventStreamCreate(
      nullptr, fse_callback, &ctx, parray.get(), since, latency, flags);

  if (!fse_stream->stream) {
    failure_reason = w_string("FSEventStreamCreate failed", W_STRING_UNICODE);
    return nullptr;
  }

  FSEventStreamScheduleWithRunLoop(
      fse_stream->stream, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);

  if (root->config.getBool("_use_fsevents_exclusions", true)) {
    auto& dirs_vec = root->ignore.getIgnoredDirs();

    size_t nitems = std::min(dirs_vec.size(), kMaxExclusions);
    size_t appended = 0;

    unique_ref<CFMutableArrayRef> ignarray{
        CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks)};
    if (!ignarray) {
      failure_reason =
          w_string("CFArrayCreateMutable failed", W_STRING_UNICODE);
      return nullptr;
    }

    for (const auto& path : dirs_vec) {
      if (const auto& subdir = watcher->subdir) {
        if (!path.piece().startsWith(*subdir)) {
          continue;
        }
        logf(DBG, "Adding exclusion: {} for subdir: {}\n", path, *subdir);
      }

      unique_ref<CFStringRef> ignpath{CFStringCreateWithBytes(
          nullptr,
          (const UInt8*)path.data(),
          path.size(),
          kCFStringEncodingUTF8,
          false)};

      if (!ignpath) {
        failure_reason =
            w_string("CFStringCreateWithBytes failed", W_STRING_UNICODE);
        return nullptr;
      }

      CFArrayAppendValue(ignarray.get(), ignpath.get());

      appended++;
      if (appended == nitems) {
        break;
      }
    }

    if (appended != 0) {
      if (!FSEventStreamSetExclusionPaths(fse_stream->stream, ignarray.get())) {
        failure_reason =
            w_string("FSEventStreamSetExclusionPaths failed", W_STRING_UNICODE);
        return nullptr;
      }
    }
  }

  return fse_stream;
}

void FSEventsWatcher::FSEventsThread(const std::shared_ptr<Root>& root) {
  unique_ref<CFFileDescriptorRef> fdref;
  // Releasing a CFFileDescriptor does not invalidate it.
  SCOPE_EXIT {
    if (fdref) {
      CFFileDescriptorInvalidate(fdref.get());
    }
    if (requestSource_) {
      CFRunLoopSourceInvalidate(requestSource_);
    }
  };
  auto fdctx = CFFileDescriptorContext();

  w_set_thread_name("fsevents ", root->root_path.view());

  {
    // Block until fsevents_root_start is waiting for our initialization
    auto wlock = items_.lock();

    fdctx.info = root.get();

    fdref.reset(CFFileDescriptorCreate(
        nullptr,
        fsePipe_.read.fd(),
        /*closeOnInvalidate=*/false, // fsePipe_ owns the descriptor
        fse_pipe_callback,
        &fdctx));
    CFFileDescriptorEnableCallBacks(fdref.get(), kCFFileDescriptorReadCallBack);
    {
      unique_ref<CFRunLoopSourceRef> fdsrc{
          CFFileDescriptorCreateRunLoopSource(nullptr, fdref.get(), 0)};
      if (!fdsrc) {
        root->failure_reason = w_string(
            "CFFileDescriptorCreateRunLoopSource failed", W_STRING_UNICODE);
        logf(ERR, "fse_thread failed: CFFileDescriptorCreateRunLoopSource");
        return;
      }
      CFRunLoopAddSource(
          CFRunLoopGetCurrent(), fdsrc.get(), kCFRunLoopDefaultMode);
    }

    auto requestCtx = CFRunLoopSourceContext();
    requestCtx.info = this;
    requestCtx.perform = performRequests;
    requestSource_ = CFRunLoopSourceCreate(nullptr, 0, &requestCtx);
    if (!requestSource_) {
      root->failure_reason =
          w_string("CFRunLoopSourceCreate failed", W_STRING_UNICODE);
      logf(ERR, "fse_thread failed: CFRunLoopSourceCreate");
      return;
    }
    CFRunLoopAddSource(
        CFRunLoopGetCurrent(), requestSource_, kCFRunLoopDefaultMode);
    runLoop_ = static_cast<CFRunLoopRef>(
        const_cast<void*>(CFRetain(CFRunLoopGetCurrent())));

    stream_ = fse_stream_make(
        root, this, kFSEventStreamEventIdSinceNow, root->failure_reason);
    if (!stream_) {
      logf(ERR, "fse_thread failed: fse_stream_make");
      return;
    }

    if (!FSEventStreamStart(stream_->stream)) {
      root->failure_reason = w_string::build(
          "FSEventStreamStart failed, look at your log file ",
          logging::log_name,
          " for lines mentioning FSEvents and see ",
          cfg_get_trouble_url(),
          "#fsevents for more information\n");
      logf(ERR, "fse_thread failed: FSEventStreamStart");
      return;
    }

    // Signal to fsevents_root_start that we're done initializing
    fseCond_.notify_one();
  }

  // Process the events stream until we get signalled to quit
  CFRunLoopRun();

  logf(DBG, "fse_thread done\n");
}

FSEventsWatcher::FSEventsWatcher(
    bool hasFileWatching,
    const Configuration& config,
    std::optional<w_string> dir)
    : Watcher(
          hasFileWatching ? "fsevents" : "dirfsevents",
          hasFileWatching ? WATCHER_HAS_PER_FILE_NOTIFICATIONS : 0),
      attemptResyncOnDrop_{config.getBool("fsevents_try_resync", false)},
      hasFileWatching_{hasFileWatching},
      enableStreamFlush_{config.getBool("fsevents_enable_stream_flush", true)},
      subdir{std::move(dir)} {
  // TODO: Add ring buffer logging for events in the shared kqueue+fsevents
  // logger.
}

FSEventsWatcher::FSEventsWatcher(
    const w_string& /*root_path*/,
    const Configuration& config,
    std::optional<w_string> dir)
    : FSEventsWatcher(
          config.getBool("fsevents_watch_files", true),
          config,
          dir) {
  json_int_t fsevents_ring_log_size =
      config.getInt("fsevents_ring_log_size", 0);
  if (fsevents_ring_log_size) {
    ringBuffer_ =
        std::make_unique<RingBuffer<FSEventsLogEntry>>(fsevents_ring_log_size);
  }
}

FSEventsWatcher::~FSEventsWatcher() {
  if (requestSource_) {
    CFRelease(requestSource_);
  }
  if (runLoop_) {
    CFRelease(runLoop_);
  }
}

bool FSEventsWatcher::start(const std::shared_ptr<Root>& root) {
  // Spin up the fsevents processing thread; it owns a ref on the root

  auto self = std::dynamic_pointer_cast<FSEventsWatcher>(shared_from_this());
  try {
    // Acquire the mutex so thread initialization waits until we release it
    auto wlock = items_.lock();

    std::thread thread([self, root]() {
      try {
        self->FSEventsThread(root);
      } catch (const std::exception& e) {
        watchman::log(watchman::ERR, "uncaught exception: ", e.what());
        if (!self->subdir) {
          root->cancel(fmt::format("FSEventsThread failed: {}", e.what()));
        }
      }

      // Ensure that we signal the condition variable before we
      // finish this thread.  That ensures that don't get stuck
      // waiting in FSEventsWatcher::start if something unexpected happens.
      self->fseCond_.notify_one();
    });
    // We have to detach because the readChangesThread may wind up
    // being the last thread to reference the watcher state and
    // cannot join itself.
    thread.detach();

    // Allow thread init to proceed; wait for its signal
    fseCond_.wait(wlock.as_lock());

    if (root->failure_reason) {
      logf(ERR, "failed to start fsevents thread: {}\n", *root->failure_reason);
      return false;
    }

    return true;
  } catch (const std::exception& e) {
    watchman::log(
        watchman::ERR, "failed to start fsevents thread: ", e.what(), "\n");
    return false;
  }
}

folly::SemiFuture<folly::Unit> FSEventsWatcher::flushPendingEvents() {
  if (!enableStreamFlush_) {
    return folly::SemiFuture<folly::Unit>::makeEmpty();
  }

  auto [p, f] = folly::makePromiseContract<folly::Unit>();

  /*
   * Here is our understanding of the FSEvents data flow as of June 2021:
   *
   * /dev/fsevents is the interface from the kernel to userspace where change
   * events are made available.
   *
   * fseventsd reads /dev/fsevents and builds an internal queue/tree that it
   * publishes to anyone using FSEvents. FSEvents holds onto that information
   * for a bit (with the configurable delay), coalesces when it can, and then
   * calls your callback. Importantly, while /dev/fsevents is presumed to
   * provide some sort of sequencing, fseventsd does not offer sequencing
   * guarantees to your callback.
   *
   * All FSEventStreamFlushSync is documented to do is flush any pending events
   * inside FSEvents/fseventsd. It will call your callback repeatedly until no
   * more events remain. It does not guarantee /dev/fsevents has been fully
   * drained.
   *
   * Indeed, FSEventFlushStream alone is not sufficient. A prior attempt to
   * avoid cookie synchronization entirely on macOS did not work.
   *
   * My assumption here is that /dev/fsevents is ordered, and so if we've
   * observed a cookie _at all_ in FSEvents, FSEvents has observed every event
   * prior to the cookie. But that does not mean all of those events have been
   * reported to watchman's fse_callback function.
   *
   * Calling FSEventStreamFlushSync after the cookie and then waiting for all
   * queued items to be processed by InMemoryView ensures the InMemoryView is up
   * to date at least with all changes made prior to the cookie being created.
   */

  // Ensure all events queued by FSEvents are pushed into wlock->items.
  FSEventStreamFlushSync(stream_->stream);

  // Now return a Future that is fulfilled when all of the items have been
  // processed by InMemoryView.
  auto wlock = items_.lock();
  wlock->syncs.push_back(std::move(p));
  fseCond_.notify_one();
  return std::move(f);
}

void FSEventsWatcher::cookieSyncTimedOut(
    std::chrono::steady_clock::time_point syncStart) {
  if (std::chrono::steady_clock::now() - syncStart <
      kMinSilenceBeforeReplacing) {
    return;
  }
  if (streamActiveAt_.load(std::memory_order_acquire) >=
      syncStart.time_since_epoch().count()) {
    // Events are arriving, so the sync is slow for another reason, such as a
    // long crawl, or the stream was replaced after the sync began. A new
    // stream would not help.
    return;
  }
  // Writing the cookie file produced no event at all. The stream can go
  // silent without an error, for example when fseventsd exits and launchd
  // restarts it, and it never recovers on its own.
  if (!replaceStreamRequested_.exchange(true)) {
    wakeFSEventsThread();
  }
}

void FSEventsWatcher::wakeFSEventsThread() {
  auto wlock = items_.lock();
  if (requestSource_) {
    CFRunLoopSourceSignal(requestSource_);
    CFRunLoopWakeUp(runLoop_);
  }
}

void FSEventsWatcher::performRequests(void* info) {
  auto watcher = static_cast<FSEventsWatcher*>(info);

  std::vector<folly::Promise<folly::Unit>> silenced;
  std::swap(silenced, *watcher->silenceRequests_.lock());
  if (!silenced.empty()) {
    FSEventStreamStop(watcher->stream_->stream);
    for (auto& promise : silenced) {
      promise.setValue();
    }
  }

  if (watcher->replaceStreamRequested_.exchange(false)) {
    watcher->replaceSilentStream();
  }
}

void FSEventsWatcher::replaceSilentStream() {
  auto root = stream_->root.lock();
  if (!root) {
    return;
  }

  std::optional<w_string> failure_reason;
  auto replacement = fse_stream_make(
      root, this, kFSEventStreamEventIdSinceNow, failure_reason);
  if (!replacement) {
    logf(
        ERR,
        "Failed to replace the silent fsevent stream ({}), will try again "
        "after the next sync timeout\n",
        failure_reason ? *failure_reason : w_string{});
    return;
  }
  if (!FSEventStreamStart(replacement->stream)) {
    logf(
        ERR,
        "FSEventStreamStart failed while replacing the silent fsevent "
        "stream, will try again after the next sync timeout\n");
    return;
  }

  logf(
      ERR,
      "fsevent stream delivered no events during a sync that timed out, "
      "so it was replaced\n");
  std::swap(stream_, replacement);
  streamActiveAt_.store(
      std::chrono::steady_clock::now().time_since_epoch().count(),
      std::memory_order_release);
  // The new stream only reports changes from now on; a crawl finds the ones
  // the old stream missed.
  root->scheduleRecrawl("the fsevent stream stopped delivering events");
}

Watcher::WaitNotifyResult FSEventsWatcher::waitNotify(int timeoutms) {
  auto wlock = items_.lock();
  // First check to see if someone added elements to these lists while the lock
  // wasn't held.
  if (!wlock->items.empty() || !wlock->syncs.empty()) {
    // Yes, let's not wait on the condition.
    return WaitNotifyResult::Ready;
  }
  fseCond_.wait_for(wlock.as_lock(), std::chrono::milliseconds(timeoutms));
  return !wlock->items.empty() || !wlock->syncs.empty()
      ? WaitNotifyResult::Ready
      : WaitNotifyResult::Timeout;
}

namespace {
bool isRootRemoved(
    const w_string& path,
    const w_string& root_path,
    const std::optional<w_string>& subdir) {
  if (subdir) {
    return path == *subdir;
  }
  return path == root_path;
}
} // namespace

Watcher::ConsumeNotifyRet FSEventsWatcher::consumeNotify(
    const std::shared_ptr<Root>& root,
    PendingChanges& coll) {
  char flags_label[128];
  std::vector<std::vector<watchman_fsevent>> items;
  std::vector<folly::Promise<folly::Unit>> syncs;
  bool cancelSelf = false;

  {
    auto wlock = items_.lock();
    std::swap(items, wlock->items);
    std::swap(syncs, wlock->syncs);
  }

  auto now = std::chrono::system_clock::now();

  for (auto& vec : items) {
    for (auto& item : vec) {
      w_expand_flags(kflags, item.flags, flags_label, sizeof(flags_label));
      logf(
          DBG,
          "fsevents: got {} {:x} {}\n",
          item.path,
          item.flags,
          flags_label);

      if (item.flags &
          (kFSEventStreamEventFlagUserDropped |
           kFSEventStreamEventFlagKernelDropped)) {
        if (!subdir) {
          root->scheduleRecrawl(flags_label);
          break;
        } else {
          w_assert(
              item.flags & kFSEventStreamEventFlagMustScanSubDirs,
              "dropped events should specify kFSEventStreamEventFlagMustScanSubDirs");
          auto reason = fmt::format("{}: {}", *subdir, flags_label);
          root->recrawlTriggered(reason.c_str());
        }
      }

      if (item.flags & kFSEventStreamEventFlagUnmount) {
        logf(
            ERR,
            "kFSEventStreamEventFlagUnmount {}, cancel watch\n",
            item.path);
        cancelSelf = true;
        break;
      }

      if ((item.flags & kFSEventStreamEventFlagItemRemoved) &&
          isRootRemoved(item.path, root->root_path, subdir)) {
        log(ERR, "Root directory removed, cancel watch\n");
        cancelSelf = true;
        break;
      }

      if (item.flags & kFSEventStreamEventFlagRootChanged) {
        logf(
            ERR,
            "kFSEventStreamEventFlagRootChanged {}, cancel watch\n",
            item.path);
        cancelSelf = true;
        break;
      }

      if (!hasFileWatching_ && item.path.size() < root->root_path.size()) {
        // The test_watch_del_all appear to trigger this?
        log(ERR,
            "Got an event on a directory parent to the root directory: {}?\n",
            item.path);
        continue;
      }

      PendingFlags flags = W_PENDING_VIA_NOTIFY;

      if (item.flags &
          (kFSEventStreamEventFlagMustScanSubDirs |
           kFSEventStreamEventFlagItemRenamed)) {
        flags.set(W_PENDING_RECURSIVE);
      } else if (item.flags & kFSEventStreamEventFlagItemRenamed) {
        // FSEvents does not reliably report the individual files renamed in the
        // hierarchy.
        flags.set(W_PENDING_NONRECURSIVE_SCAN);
      } else if (!hasFileWatching_) {
        flags.set(W_PENDING_NONRECURSIVE_SCAN);
      }

      if (item.flags &
          (kFSEventStreamEventFlagUserDropped |
           kFSEventStreamEventFlagKernelDropped)) {
        flags.set(W_PENDING_IS_DESYNCED);
      }

      coll.add(item.path, now, flags);

      if (hasFileWatching_ && item.path.size() > root->root_path.size() &&
          (item.flags &
           (kFSEventStreamEventFlagItemRenamed |
            kFSEventStreamEventFlagItemCreated |
            kFSEventStreamEventFlagItemRemoved))) {
        // When the list of directory entries is modified, we hear
        // about the modification, but perhaps not the directory
        // change itself. Its mtime probably changed, so synthesize
        // an event to consider it for examination.
        //
        // Note these two issues:
        // - https://github.com/meta/watchman/issues/305
        // - https://github.com/meta/watchman/issues/307
        //
        // Watchman does not guarantee minimal notifications, but limiting
        // the event types above should avoid unnecessary results in
        // queries.
        coll.add(item.path.dirName(), now, W_PENDING_VIA_NOTIFY);
      }
    }
  }

  for (auto& sync : syncs) {
    coll.addSync(std::move(sync));
  }

  return {cancelSelf};
}

void FSEventsWatcher::stopThreads() {
  write(fsePipe_.write.fd(), "X", 1);
}

std::unique_ptr<DirHandle> FSEventsWatcher::startWatchDir(
    const std::shared_ptr<Root>&,
    const char* path) {
  return openDir(path);
}

json_ref FSEventsWatcher::getDebugInfo() {
  json_ref events = json_null();
  if (ringBuffer_) {
    std::vector<json_ref> elements;
    for (auto& entry : ringBuffer_->readAll()) {
      elements.push_back(entry.asJsonValue());
    }
    events = json_array(std::move(elements));
  }
  return json_object({
      {"events", events},
      {"total_event_count", json_integer(totalEventsSeen_.load())},
  });
}

void FSEventsWatcher::clearDebugInfo() {
  // This is just debug info so small races are not problematic. To avoid races,
  // totalEventsSeen_ could be stored directly if ringBuffer_ is null, or as the
  // difference between currentHead() - lastClear_ if not null.
  totalEventsSeen_.store(0, std::memory_order_release);
  if (ringBuffer_) {
    ringBuffer_->clear();
  }
}

static RegisterWatcher<FSEventsWatcher> reg("fsevents");

// A helper command to facilitate testing that we can successfully
// resync the stream. An optional count makes that many streams in a row
// report a drop: the current one and each replacement after it.
UntypedResponse FSEventsWatcher::cmd_debug_fsevents_inject_drop(
    Client* client,
    const json_ref& args) {
  /* resolve the root */
  auto nargs = json_array_size(args);
  if (nargs != 2 && nargs != 3) {
    throw ErrorResponse(
        "wrong number of arguments for 'debug-fsevents-inject-drop'");
  }
  int64_t count = nargs == 3 ? args.array()[2].asInt() : 1;
  if (count < 1) {
    throw ErrorResponse("debug-fsevents-inject-drop count must be at least 1");
  }

  auto root = resolveRoot(client, args);

  auto watcher = watcherFromRoot(root);
  if (!watcher) {
    throw ErrorResponse("root is not using the fsevents watcher");
  }

  if (!watcher->attemptResyncOnDrop_) {
    throw ErrorResponse("fsevents_try_resync is not enabled");
  }

  FSEventStreamEventId last_good;

  {
    auto wlock = watcher->items_.lock();
    last_good = watcher->stream_->last_good;
    watcher->stream_->inject_drop = true;
    watcher->injectDropsAfterResync_ = static_cast<int>(count - 1);
  }

  UntypedResponse resp;
  resp.set("last_good", json_integer(last_good));
  return resp;
}
W_CMD_REG(
    "debug-fsevents-inject-drop",
    FSEventsWatcher::cmd_debug_fsevents_inject_drop,
    CMD_DAEMON,
    w_cmd_realpath_root);

// A helper command to test recovery from a stream that stops delivering
// events without reporting an error, as streams do when fseventsd exits.
// Stops the stream behind the watcher's back.
UntypedResponse FSEventsWatcher::cmd_debug_fsevents_silence_stream(
    Client* client,
    const json_ref& args) {
  if (json_array_size(args) != 2) {
    throw ErrorResponse(
        "wrong number of arguments for 'debug-fsevents-silence-stream'");
  }

  auto root = resolveRoot(client, args);

  auto watcher = watcherFromRoot(root);
  if (!watcher) {
    throw ErrorResponse("root is not using the fsevents watcher");
  }

  auto [promise, future] = folly::makePromiseContract<folly::Unit>();
  watcher->silenceRequests_.lock()->push_back(std::move(promise));
  watcher->wakeFSEventsThread();
  std::move(future).get(std::chrono::seconds(10));

  return UntypedResponse{};
}
W_CMD_REG(
    "debug-fsevents-silence-stream",
    FSEventsWatcher::cmd_debug_fsevents_silence_stream,
    CMD_DAEMON,
    w_cmd_realpath_root);

} // namespace watchman

#endif // HAVE_FSEVENTS

/* vim:ts=2:sw=2:et:
 */
