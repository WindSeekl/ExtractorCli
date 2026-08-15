import fs from 'node:fs';

const [, , port, tilesetUrl, screenshotPath, mode] = process.argv;
if (!port || !tilesetUrl || !screenshotPath) {
  throw new Error('usage: node layerview_cdp_smoke.mjs PORT TILESET_URL SCREENSHOT_PATH');
}

const pages = await (await fetch(`http://127.0.0.1:${port}/json/list`)).json();
const page = pages.find(item => item.type === 'page');
if (!page) throw new Error('LayerView renderer page was not found');
const socket = new WebSocket(page.webSocketDebuggerUrl);
await new Promise((resolve, reject) => {
  socket.addEventListener('open', resolve, {once: true});
  socket.addEventListener('error', reject, {once: true});
});
let sequence = 0;
const pending = new Map();
const responses = [];
const failures = [];
const requestUrls = new Map();
socket.addEventListener('message', event => {
  const message = JSON.parse(event.data);
  if (message.method === 'Network.requestWillBeSent') {
    requestUrls.set(message.params.requestId, message.params.request.url);
  } else if (message.method === 'Network.responseReceived') {
    responses.push({url: message.params.response.url, status: message.params.response.status});
  } else if (message.method === 'Network.loadingFailed') {
    failures.push({url: requestUrls.get(message.params.requestId) || '', error: message.params.errorText});
  }
  if (message.id && pending.has(message.id)) {
    const {resolve, reject} = pending.get(message.id);
    pending.delete(message.id);
    message.error ? reject(new Error(JSON.stringify(message.error))) : resolve(message.result);
  }
});
function call(method, params = {}) {
  const id = ++sequence;
  socket.send(JSON.stringify({id, method, params}));
  return new Promise((resolve, reject) => pending.set(id, {resolve, reject}));
}
async function evaluate(expression) {
  const result = await call('Runtime.evaluate', {expression, returnByValue: true, awaitPromise: true});
  if (result.exceptionDetails) throw new Error(result.exceptionDetails.text);
  return result.result.value;
}

await call('Page.enable');
await call('Runtime.enable');
await call('Network.enable');
await call('Network.setBlockedURLs', {
  urls: mode === '--block-external' ? ['*TopModels/*/External/*'] : []
});
await evaluate(`(() => {
  [...document.querySelectorAll('button')].filter(item => item.textContent.trim() === '移除').forEach(item => item.click());
  performance.clearResourceTimings();
  return true;
})()`);
await new Promise(resolve => setTimeout(resolve, 1500));
const loaded = await evaluate(`(() => {
  const inputs = [...document.querySelectorAll('input')];
  const input = inputs.find(item => /tileset|地址/i.test(item.placeholder || '')) || inputs[0];
  if (!input) return {ok:false, reason:'input missing'};
  const setter = Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value').set;
  setter.call(input, ${JSON.stringify(tilesetUrl)});
  input.dispatchEvent(new Event('input', {bubbles:true}));
  input.dispatchEvent(new Event('change', {bubbles:true}));
  const button = [...document.querySelectorAll('button')].find(item => item.textContent.includes('加载模型'));
  if (!button) return {ok:false, reason:'load button missing'};
  button.click();
  return {ok:true};
})()`);
if (!loaded.ok) throw new Error(loaded.reason);

await new Promise(resolve => setTimeout(resolve, 4000));
const located = await evaluate(`(() => {
  const locate = [...document.querySelectorAll('button')].find(item => item.textContent.trim() === '定位');
  if (locate) locate.click();
  return Boolean(locate);
})()`);
if (!located) throw new Error('LayerView locate button was not found');
const deadline = Date.now() + 75000;
while (Date.now() < deadline && !responses.some(item => item.url.includes('/TopModels/') && item.url.includes('.b3dm') && item.status === 200)) {
  await new Promise(resolve => setTimeout(resolve, 2000));
}
await new Promise(resolve => setTimeout(resolve, 5000));
const state = await evaluate(`(() => ({
  text: document.body.innerText.slice(-2500),
  topModels: performance.getEntriesByType('resource').map(item => item.name).filter(name => name.includes('/TopModels/'))
}))()`);
state.responses = responses.filter(item => item.url.includes('/TopModels/'));
state.loadingFailures = failures;
const unexpectedFailures = failures.filter(item => !(mode === '--block-external' && item.url.includes('/External/')));
if (unexpectedFailures.length) {
  throw new Error(`unexpected resource failures: ${JSON.stringify(unexpectedFailures)}`);
}
if (!state.topModels.length || !state.responses.some(item => item.url.includes('.b3dm') && item.status === 200)) {
  throw new Error(`top model was not requested successfully: ${JSON.stringify(state)}`);
}
if (mode === '--far') {
  for (let index = 0; index < 5; index += 1) {
    await call('Input.dispatchMouseEvent', {
      type: 'mouseWheel', x: 1000, y: 450, deltaX: 0, deltaY: 300
    });
    await new Promise(resolve => setTimeout(resolve, 150));
  }
  await new Promise(resolve => setTimeout(resolve, 3000));
}
const capture = await call('Page.captureScreenshot', {format: 'png', captureBeyondViewport: false});
fs.writeFileSync(screenshotPath, Buffer.from(capture.data, 'base64'));
console.log(JSON.stringify(state));
socket.close();
