const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const { createRequire } = require('node:module');
const { test } = require('node:test');
const { configFileChildren, configFileParent } = require('../out/configFileTree');

const plain = value => JSON.parse(JSON.stringify(value));

function fixture() {
  const root = path.resolve(__dirname, 'project');
  const uri = relative => {
    const fsPath = path.isAbsolute(relative) ? relative : path.join(root, relative);
    return { scheme: 'file', fsPath, toString: () => `file:///${fsPath.replace(/\\/g, '/')}` };
  };
  const paths = ['Shaders/Lighting/shared.glsl', 'Shaders/Post/shared.glsl', 'root.glsl'];
  const state = {
    commands: new Map(), views: new Map(), checkboxHandlers: new Map(), picks: [], dialogs: [], inputs: [], pickRequests: [], inputRequests: [], writes: [],
    removedConfigs: [], configurationPushes: 0,
    data: {
      globalMacros: { KEEP: { value: '1', enabled: true } },
      fileMacros: Object.fromEntries(paths.map(key => [uri(key).toString(), { TEST: { value: '2', enabled: true } }])),
      shaderConfigs: Object.fromEntries(paths.map(key => [key, { shaderStage: 'frag' }])),
    },
  };
  const disposable = () => ({ dispose() {} });
  class EventEmitter {
    callbacks = new Set();
    event = callback => { this.callbacks.add(callback); return disposable(); };
    fire = value => { for (const callback of this.callbacks) callback(value); };
  }
  class TreeItem { constructor(label, collapsibleState) { Object.assign(this, { label, collapsibleState }); } }
  class ThemeIcon { static File = 'file'; constructor(id) { this.id = id; } }
  const vscode = {
    EventEmitter, TreeItem, ThemeIcon,
    TreeItemCollapsibleState: { None: 0, Collapsed: 1, Expanded: 2 },
    TreeItemCheckboxState: { Unchecked: 0, Checked: 1 },
    Uri: { parse: value => uri(value.replace(/^file:\/\/\//, '')), file: uri },
    commands: { registerCommand: (name, callback) => { state.commands.set(name, callback); return disposable(); } },
    window: {
      activeTextEditor: { document: { languageId: 'glsl', uri: uri(paths[0]) } },
      registerTreeDataProvider: (name, provider) => { state.views.set(name, provider); return disposable(); },
      createTreeView: (name, options) => {
        state.views.set(name, options.treeDataProvider);
        return { dispose() {}, onDidChangeCheckboxState: callback => {
          state.checkboxHandlers.set(name, callback);
          return disposable();
        } };
      },
      showInformationMessage() {}, showWarningMessage: async (_message, _options, action) => action,
      showQuickPick: async (items, options) => {
        state.pickRequests.push({ items, options });
        const next = state.picks.shift();
        return typeof next === 'function' ? next(items, options) : next;
      },
      showOpenDialog: async () => state.dialogs.shift(),
      showInputBox: async options => { state.inputRequests.push(options); return state.inputs.shift(); },
    },
    workspace: {
      workspaceFolders: [{ uri: uri(root) }], textDocuments: [],
      getConfiguration: () => ({ get: (_key, fallback) => fallback }),
      asRelativePath: file => path.relative(root, file.fsPath).replace(/\\/g, '/'),
    },
  };
  const out = path.resolve(__dirname, '../out');
  const modules = new Map();
  function load(name) {
    if (modules.has(name)) return modules.get(name);
    const file = path.join(out, `${name}.js`);
    const localRequire = createRequire(file);
    const exports = {};
    modules.set(name, exports);
    const mocks = {
      vscode,
      fs: {
        existsSync: () => true,
        readFileSync: () => JSON.stringify(state.data),
        writeFileSync: (_file, value) => { state.data = JSON.parse(value); state.writes.push(state.data); },
      },
      './extension': {
        pushConfiguration() { state.configurationPushes++; },
        notifyRemoveConfig(key) { state.removedConfigs.push(key); },
      },
    };
    vm.runInNewContext(fs.readFileSync(file, 'utf8'), {
      exports,
      require: target => mocks[target] ?? (['./sidebar', './shaderConfig'].includes(target)
        ? load(target.slice(2)) : localRequire(target)),
      process: { env: {} }, console,
    }, { filename: file });
    return exports;
  }
  const sidebar = load('sidebar');
  sidebar.activateSidebar({ globalStorageUri: uri(root), subscriptions: [] }, { isRunning: () => false });
  const { ShaderConfigProvider } = load('shaderConfig');
  state.views.set('glsld.shaderConfig', new ShaderConfigProvider());
  return { state, vscode, sidebar, uri };
}

test('directory entries group Windows/POSIX separators and sort folders before files', () => {
  const files = [
    { key: 'first', displayPath: 'Shaders\\Lighting\\same.glsl' },
    { key: 'second', displayPath: 'Shaders/Post/same.glsl' },
    { key: 'root', displayPath: 'root.glsl' },
  ];
  const root = configFileChildren(files);
  assert.deepEqual(root.map(node => node.label), ['Shaders', 'root.glsl']);
  const shaders = configFileChildren(files, 'Shaders');
  assert.deepEqual(shaders.map(node => node.label), ['Lighting', 'Post']);
  assert.equal(configFileChildren(files, 'Shaders/Lighting')[0].key, 'first');
  assert.equal(configFileChildren(files, 'Shaders/Post')[0].key, 'second');
  assert.deepEqual(configFileParent('Shaders/Post/same.glsl'), { kind: 'configFolder', folderPath: 'Shaders/Post', label: 'Post' });
  assert.equal(configFileParent('root.glsl'), undefined);
});

test('all file configuration views group files into folders and retain their property children and parents', () => {
  const { state } = fixture();
  assert.equal(state.views.has('glsld.compileStages'), false);
  for (const view of ['glsld.fileVariant', 'glsld.shaderConfig']) {
    const provider = state.views.get(view);
    const roots = provider.getChildren();
    const shaders = roots.find(node => node.kind === 'configFolder');
    assert.equal(provider.getTreeItem(shaders).label, 'Shaders');
    assert.equal(provider.getTreeItem(shaders).collapsibleState, 1);
    const lighting = provider.getChildren(shaders).find(node => node.label === 'Lighting');
    const file = provider.getChildren(lighting)[0];
    assert.equal(provider.getTreeItem(file).label, 'shared.glsl');
    assert.equal(provider.getParent(file).folderPath, 'Shaders/Lighting');
    const properties = provider.getChildren(file);
    assert.ok(properties.length > 0);
    assert.equal(provider.getParent(properties[0]).kind, file.kind);
    assert.equal(provider.getParent(lighting).folderPath, 'Shaders');
    assert.equal(provider.getParent(shaders), undefined);
  }
  assert.equal(state.writes.length, 0, 'Rendering directory trees must not rewrite stored file keys');
});

test('compile group controls are unavailable while diagnostic and shader configuration settings remain', () => {
  const { state } = fixture();
  const manifest = require('../package.json');
  assert.equal(state.views.has('glsld.compileGroups'), false);
  for (const name of state.commands.keys()) { assert.doesNotMatch(name, /compile/i); }
  for (const command of manifest.contributes.commands) { assert.doesNotMatch(command.command, /compile/i); }
  for (const views of Object.values(manifest.contributes.views)) {
    assert.equal(views.some(view => view.id === 'glsld.compileGroups'), false);
  }
  assert.equal(manifest.contributes.configuration.properties['glsld.compileMaxConcurrency'], undefined);
  assert.ok(manifest.contributes.configuration.properties['glsld.glslc.path']);
  assert.ok(manifest.contributes.configuration.properties['glsld.diagnostics.enabled']);
  assert.ok(state.views.has('glsld.shaderConfig'));
});

test('nested macro files retain URI keys, context actions and checkbox toggles even with matching basenames', async () => {
  const { state, uri } = fixture();
  const originalConfigs = plain(state.data.shaderConfigs);
  const provider = state.views.get('glsld.fileVariant');
  const shaders = provider.getChildren().find(node => node.kind === 'configFolder');
  const folders = provider.getChildren(shaders);
  const lighting = provider.getChildren(folders.find(node => node.label === 'Lighting'))[0];
  const post = provider.getChildren(folders.find(node => node.label === 'Post'))[0];
  const lightingKey = uri('Shaders/Lighting/shared.glsl').toString();
  const postKey = uri('Shaders/Post/shared.glsl').toString();
  assert.equal(provider.getTreeItem(lighting).label, provider.getTreeItem(post).label);
  assert.notEqual(provider.getTreeItem(lighting).id, provider.getTreeItem(post).id);
  assert.equal(provider.getTreeItem(lighting).contextValue, 'fileMacroFile');
  assert.equal(provider.getTreeItem(lighting).tooltip, 'Shaders/Lighting/shared.glsl');

  state.inputs.push('EXTRA', '9');
  await state.commands.get('glsld.addFileMacro')(post);
  assert.deepEqual(state.data.fileMacros[postKey].EXTRA, { value: '9', enabled: true });
  assert.equal(state.data.fileMacros[lightingKey].EXTRA, undefined);
  const testMacro = provider.getChildren(lighting)[0];
  assert.equal(provider.getTreeItem(testMacro).contextValue, 'macro');
  state.inputs.push('RENAMED', '4');
  await state.commands.get('glsld.editFileMacro')(testMacro);
  assert.equal(state.data.fileMacros[lightingKey].TEST, undefined);
  assert.deepEqual(state.data.fileMacros[lightingKey].RENAMED, { value: '4', enabled: true });
  const renamed = provider.getChildren(lighting)[0];
  state.checkboxHandlers.get('glsld.fileVariant')({ items: [[renamed, 0]] });
  assert.equal(state.data.fileMacros[lightingKey].RENAMED.enabled, false);
  assert.equal(provider.getTreeItem(provider.getChildren(lighting)[0]).checkboxState, 0);
  await state.commands.get('glsld.deleteFileMacro')(renamed);
  assert.equal(state.data.fileMacros[lightingKey], undefined);
  await state.commands.get('glsld.removeFileFromList')(post);
  assert.equal(state.data.fileMacros[postKey], undefined);
  assert.equal(Object.keys(state.data.fileMacros).length, 1);
  assert.deepEqual(state.data.shaderConfigs, originalConfigs);
});

test('nested shader configuration properties edit and remove the original keys, independently of matching basenames', async () => {
  const { state } = fixture();
  const originalMacros = plain(state.data.fileMacros);
  const provider = state.views.get('glsld.shaderConfig');
  const shaders = provider.getChildren().find(node => node.kind === 'configFolder');
  const folders = provider.getChildren(shaders);
  const lighting = provider.getChildren(folders.find(node => node.label === 'Lighting'))[0];
  const post = provider.getChildren(folders.find(node => node.label === 'Post'))[0];
  assert.equal(provider.getTreeItem(lighting).label, provider.getTreeItem(post).label);
  assert.notEqual(provider.getTreeItem(lighting).id, provider.getTreeItem(post).id);
  assert.equal(provider.getTreeItem(lighting).contextValue, 'fileConfig');
  assert.equal(provider.getTreeItem(lighting).tooltip, lighting.key);
  const stage = provider.getChildren(lighting)[0];
  assert.equal(provider.getTreeItem(stage).contextValue, 'configProp');
  state.picks.push('mesh');
  await provider.editProperty(stage);
  assert.deepEqual(state.data.shaderConfigs[lighting.key], { shaderStage: 'mesh' });
  assert.deepEqual(state.data.shaderConfigs[post.key], { shaderStage: 'frag' });
  await provider.removeConfig(post);
  assert.equal(state.data.shaderConfigs[post.key], undefined);
  assert.deepEqual(state.removedConfigs, [post.key]);
  assert.equal(state.configurationPushes, 2);
  assert.deepEqual(state.data.fileMacros, originalMacros);
});
