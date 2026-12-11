import { promises as fs } from 'fs';
import path = require('path');
import type nsfw = require('./index');

type OptionalNativeOptions = 'nativeBinding' | 'maxQueuedEvents' | 'coalesceEvents' | 'errorCallback' |
  'gitignoreConfig';

export interface NativeBinding {
  // recursive: internal, false only reports the entries of watchPath itself, and follows no symlink. Defaults to true.
  new (watchPath: string, eventCallback: EventCallback,
    options: Required<Omit<nsfw.Options, OptionalNativeOptions>> & {
      gitignoreConfig?: nsfw.GitignoreConfig;
      recursive?: boolean;
      sharedInotify?: boolean;
      maxQueuedEvents?: number;
      coalesceEvents?: boolean;
      errorCallback: (error: unknown, details?: nsfw.WatchErrorDetails) => void;
    }): nsfw.NSFW;
  getAllocatedInstanceCount?: () => number;
}

type EventCallback = (events: nsfw.FileChangeEvent[]) => void;

// webpack rewrites a require() of a computed path into a lookup among the modules it bundled, which never finds a .node
// file on disk.
declare const __webpack_require__: unknown;
declare const __non_webpack_require__: NodeJS.Require;
const runtimeRequire: NodeJS.Require = typeof __webpack_require__ === 'function' ? __non_webpack_require__ : require;

// require() caches by resolved file name, so every watcher of a file in a thread shares one addon. Distinct files, such
// as copies of the same binary, are separate addons with separate state.
function loadBindingFile(file: string): NativeBinding {
  try {
    return runtimeRequire(file) as NativeBinding;
  } catch (error) {
    throw bindingLoadError(file, (error as Error).message, error);
  }
}

function bindingLoadError(file: string, reason: string, cause?: unknown): Error {
  return new Error(`nsfw could not load its native binding from ${file}: ${reason}`, { cause });
}

// Loaded on first use, so that importing nsfw works where only an explicit nativeBinding can locate the addon.
let defaultBinding: NativeBinding | undefined;
export function loadDefaultBinding(): NativeBinding {
  if (defaultBinding === undefined) {
    let file: string;
    try {
      // A local build in build/Release wins over the prebuilt binary for this platform in prebuilds/.
      // eslint-disable-next-line @typescript-eslint/no-require-imports
      file = require('node-gyp-build').path(path.join(__dirname, '..', '..'));
    } catch (error) {
      throw new Error(`nsfw could not find its native binding (${(error as Error).message.trim()}). Set the ` +
        'nativeBinding option or the NSFW_NATIVE_BINDING environment variable to the absolute path of its .node file.',
      { cause: error });
    }
    defaultBinding = loadBindingFile(file);
  }
  return defaultBinding;
}

// require() runs a file without the .node extension as JavaScript, tries other files and directories when the one
// named is missing, and resolves a relative path against a working directory that a packaged app rarely controls.
async function loadBindingPath(file: string, invalid: string): Promise<NativeBinding> {
  if (!path.isAbsolute(file) || path.extname(file) !== '.node') throw new TypeError(invalid);
  const stats = await fs.stat(file).catch((error: NodeJS.ErrnoException) => {
    if (error.code === 'ENOENT') return undefined;
    throw bindingLoadError(file, error.code ?? error.message, error);
  });
  if (!stats?.isFile()) throw bindingLoadError(file, 'no such file');
  return loadBindingFile(file);
}

export async function resolveBinding(nativeBinding: unknown): Promise<NativeBinding> {
  if (nativeBinding === undefined) {
    const fromEnvironment = process.env.NSFW_NATIVE_BINDING;
    return fromEnvironment ?
      loadBindingPath(fromEnvironment, 'NSFW_NATIVE_BINDING must be the absolute path to a .node file.') :
      loadDefaultBinding();
  }
  const invalid = 'nativeBinding must be the absolute path to a .node file or the addon loaded from one.';
  if (typeof nativeBinding === 'string') return loadBindingPath(nativeBinding, invalid);
  // The addon exports the watcher class itself.
  if (typeof nativeBinding === 'function' && typeof nativeBinding.prototype?.start === 'function') {
    return nativeBinding as NativeBinding;
  }
  throw new TypeError(invalid);
}
