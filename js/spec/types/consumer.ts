// Compiled with `tsc --noEmit` against the published declarations, so a change to the public types that breaks this
// usage fails the build. With `isolatedModules`, as projects built with esbuild, SWC or Babel are type-checked:
// TypeScript rejects reading a const enum from declarations there (TS2748), so the enums must not be const (#323).
import nsfw = require('nsfw');

async function watch(): Promise<void> {
  const gitignoreConfig: nsfw.GitignoreConfig = {
    ignoreCase: false,
    infoExcludePath: '/repo/.git/info/exclude',
    excludesFilePath: null
  };
  const options: Partial<nsfw.Options> = {
    debounceMS: 100,
    errorCallback: (error: Error) => { throw error; },
    excludedPaths: ['/watched/ignored'],
    excludedPatterns: ['*.log', '!keep.log'],
    respectGitignore: true,
    gitignoreConfig,
    followFileSymlinks: true,
    maxQueuedEvents: 1000000,
    coalesceEvents: true
  };
  const watcher: nsfw.NSFW = await nsfw('/watched', (events: nsfw.FileChangeEvent[]) => {
    for (const event of events) {
      switch (event.action) {
        case nsfw.actions.CREATED:
        case nsfw.actions.DELETED:
        case nsfw.actions.MODIFIED: {
          const changed: nsfw.CreatedFileEvent | nsfw.DeletedFileEvent | nsfw.ModifiedFileEvent = event;
          const file: string = changed.file;
          const isDirectory: boolean = changed.kind === nsfw.kinds.DIRECTORY;
          void [file, isDirectory];
          break;
        }
        case nsfw.ActionType.RENAMED: {
          const renamed: nsfw.RenamedFileEvent = event;
          const moved: string[] = [renamed.directory, renamed.oldFile, renamed.newDirectory, renamed.newFile];
          const kind: nsfw.EntryKind = renamed.kind;
          void [moved, kind];
          break;
        }
        default: {
          const unreachable: never = event;
          void unreachable;
        }
      }
    }
  }, options);
  await nsfw('/watched', () => {});
  await nsfw('/watched', () => {}, { nativeBinding: '/app/resources/nsfw.node' });
  const addon: nsfw.NativeAddon = class {} as unknown as nsfw.NativeAddon;
  await nsfw('/watched', () => {}, { nativeBinding: addon });
  await nsfw('/watched', () => {}, {
    errorCallback(error: Error, details) {
      const { reason, lossSource }: nsfw.WatchErrorDetails = details;
      const classified: nsfw.WatchErrorReason = reason;
      switch (classified) {
        case 'root-changed':
        case 'events-lost':
        case 'backend-error':
          void error;
          break;
        default: {
          const unreachable: never = classified;
          void unreachable;
        }
      }
      if (lossSource !== undefined) {
        switch (lossSource) {
          case 'shared-inotify-queue':
          case 'private-inotify-queue':
          case 'inotify-subscription-queue':
          case 'delivery-queue':
            break;
          default: {
            const unreachable: never = lossSource;
            void unreachable;
          }
        }
      }
    }
  });
  // @ts-expect-error Only published reasons are accepted.
  const unknownReason: nsfw.WatchErrorReason = 'unknown';
  void unknownReason;
  // @ts-expect-error Only published loss sources are accepted.
  const unknownLossSource: nsfw.LossSource = 'unknown';
  void unknownLossSource;

  const started: Promise<void> = watcher.start();
  await started;
  await watcher.pause();
  await watcher.resume();
  const paths: string[] = await watcher.updateExcludedPaths(await watcher.getExcludedPaths());
  const patterns: string[] = await watcher.updateExcludedPatterns(await watcher.getExcludedPatterns());
  const reloaded: Promise<void> = watcher.reloadGitignore();
  await reloaded;
  void [paths, patterns];
  const { stop } = watcher;
  await stop();

  const generic: nsfw.GenericFileEvent<nsfw.ActionType.CREATED> =
    { action: 0, kind: nsfw.EntryKind.FILE, directory: '/', file: 'a' };
  const renamedAction: nsfw.ActionType.RENAMED = nsfw.actions.RENAMED;
  void [generic, renamedAction];

  // A value read from `actions` or `kinds` widens to its enum, so the variable can take the other members.
  let lastAction = nsfw.actions.CREATED;
  lastAction = nsfw.ActionType.DELETED;
  let lastKind = nsfw.kinds.FILE;
  lastKind = nsfw.kinds.DIRECTORY;
  const { CREATED, RENAMED } = nsfw.actions;
  const seen = [CREATED];
  seen.push(RENAMED);
  // Unlike the enums, `actions` and `kinds` don't map values back to names.
  const everyAction: nsfw.ActionType[] = Object.values(nsfw.actions);
  const everyKind: nsfw.EntryKind[] = Object.values(nsfw.kinds);
  const actionName: string = nsfw.ActionType[nsfw.actions.RENAMED];
  void [lastAction, lastKind, seen, everyAction, everyKind, actionName];

  // @ts-expect-error The watched path is a string.
  await nsfw(1, () => {});
  // @ts-expect-error The event callback is required.
  await nsfw('/watched');
  // @ts-expect-error Unknown options are rejected.
  await nsfw('/watched', () => {}, { debounce: 100 });
  // @ts-expect-error coalesceEvents is a boolean.
  await nsfw('/watched', () => {}, { coalesceEvents: 'yes' });
  // @ts-expect-error nativeBinding is a path or the loaded addon.
  await nsfw('/watched', () => {}, { nativeBinding: 1 });
  // @ts-expect-error Excludes files take an absolute path or null.
  await nsfw('/watched', () => {}, { gitignoreConfig: { excludesFilePath: false } });
  // @ts-expect-error A class that does not build watchers is not the addon.
  await nsfw('/watched', () => {}, { nativeBinding: class {} });
  // @ts-expect-error A renamed event has no `file`.
  const missing: nsfw.RenamedFileEvent['file'] = '';
  // @ts-expect-error `actions` is read-only.
  nsfw.actions.CREATED = nsfw.ActionType.DELETED;
  // @ts-expect-error `kinds` is read-only.
  nsfw.kinds.FILE = nsfw.EntryKind.DIRECTORY;
  // @ts-expect-error `actions` has no reverse mapping.
  void nsfw.actions[nsfw.ActionType.RENAMED];
  // @ts-expect-error Each member of `actions` keeps its own type.
  const created: nsfw.ActionType.CREATED = nsfw.actions.RENAMED;
  void created;
  // @ts-expect-error Every event tells its kind.
  const unkinded: nsfw.DeletedFileEvent = { action: nsfw.actions.DELETED, directory: '/', file: 'a' };
  void unkinded;
  // @ts-expect-error Internals are not part of the declarations.
  void nsfw._native;
  void missing;
}

void watch;
