(() => {
  'use strict';

  const ENV_SENSING_SERVICE = 0x181A;
  const HEALTH_THERMOMETER_SERVICE = 0x1809;
  const BATTERY_SERVICE = 0x180F;

  const TEMPERATURE_CHAR = 0x2A6E;
  const HUMIDITY_CHAR = 0x2A6F;
  const TEMP_MEASUREMENT_CHAR = 0x2A1C;

  const SENSOR_SERVICES = [ENV_SENSING_SERVICE, HEALTH_THERMOMETER_SERVICE];

  const scanBtn = document.getElementById('scanBtn');
  const disconnectBtn = document.getElementById('disconnectBtn');
  const statusEl = document.getElementById('status');
  const deviceListEl = document.getElementById('deviceList');
  const connectedDeviceEl = document.getElementById('connectedDevice');
  const temperatureEl = document.getElementById('temperature');
  const humidityEl = document.getElementById('humidity');
  const lastUpdatedEl = document.getElementById('lastUpdated');
  const logEl = document.getElementById('log');
  const unsupportedEl = document.getElementById('unsupported');

  const knownDevices = new Map();
  let currentDevice = null;
  let currentServer = null;
  let activeCharacteristics = [];

  if (!navigator.bluetooth) {
    unsupportedEl.hidden = false;
    scanBtn.disabled = true;
    setStatus('Web Bluetooth unavailable', 'err');
    return;
  }

  scanBtn.addEventListener('click', onScan);
  disconnectBtn.addEventListener('click', onDisconnect);

  async function onScan() {
    try {
      setStatus('Opening device chooser…');
      log('Requesting device advertising an environmental-sensing service…');
      const device = await navigator.bluetooth.requestDevice({
        filters: SENSOR_SERVICES.map((s) => ({ services: [s] })),
        optionalServices: [BATTERY_SERVICE],
      });
      addDeviceToList(device);
      setStatus(`Selected ${device.name || device.id}`, 'ok');
      log(`Selected: ${device.name || '(unnamed)'} [${device.id}]`);
    } catch (err) {
      if (err && err.name === 'NotFoundError') {
        setStatus('Scan cancelled', 'warn');
        log('Scan cancelled — no device chosen.');
      } else {
        setStatus(`Scan failed: ${err.message}`, 'err');
        log(`Scan error: ${err.message}`);
      }
    }
  }

  function addDeviceToList(device) {
    if (knownDevices.has(device.id)) {
      return;
    }
    knownDevices.set(device.id, device);

    const empty = deviceListEl.querySelector('.empty');
    if (empty) empty.remove();

    const li = document.createElement('li');
    li.className = 'device-item';
    li.dataset.deviceId = device.id;

    const meta = document.createElement('div');
    meta.className = 'device-meta';
    const name = document.createElement('span');
    name.className = 'device-name';
    name.textContent = device.name || '(unnamed device)';
    const id = document.createElement('span');
    id.className = 'device-id';
    id.textContent = device.id;
    meta.append(name, id);

    const connectBtn = document.createElement('button');
    connectBtn.type = 'button';
    connectBtn.textContent = 'Connect';
    connectBtn.addEventListener('click', () => connectToDevice(device, connectBtn));

    li.append(meta, connectBtn);
    deviceListEl.append(li);
  }

  async function connectToDevice(device, button) {
    if (currentDevice && currentDevice.id !== device.id) {
      await onDisconnect();
    }
    try {
      button.disabled = true;
      button.textContent = 'Connecting…';
      setStatus(`Connecting to ${device.name || device.id}…`);
      log(`GATT connect → ${device.name || device.id}`);

      device.addEventListener('gattserverdisconnected', onGattDisconnected);
      const server = await device.gatt.connect();

      currentDevice = device;
      currentServer = server;
      connectedDeviceEl.textContent = `Connected: ${device.name || device.id}`;
      disconnectBtn.disabled = false;

      await subscribeToSensors(server);

      button.textContent = 'Connected';
      setStatus('Connected', 'ok');
    } catch (err) {
      log(`Connect error: ${err.message}`);
      setStatus(`Connect failed: ${err.message}`, 'err');
      button.disabled = false;
      button.textContent = 'Connect';
    }
  }

  async function subscribeToSensors(server) {
    activeCharacteristics = [];
    let foundAny = false;

    const env = await getServiceOrNull(server, ENV_SENSING_SERVICE);
    if (env) {
      foundAny =
        (await tryBindCharacteristic(env, TEMPERATURE_CHAR, handleEnvTemperature)) ||
        foundAny;
      foundAny =
        (await tryBindCharacteristic(env, HUMIDITY_CHAR, handleEnvHumidity)) ||
        foundAny;
    }

    const therm = await getServiceOrNull(server, HEALTH_THERMOMETER_SERVICE);
    if (therm) {
      foundAny =
        (await tryBindCharacteristic(therm, TEMP_MEASUREMENT_CHAR, handleThermometer)) ||
        foundAny;
    }

    if (!foundAny) {
      log('Device exposes no readable temperature/humidity characteristic.');
      setStatus('No sensor characteristics found', 'warn');
    }
  }

  async function getServiceOrNull(server, uuid) {
    try {
      return await server.getPrimaryService(uuid);
    } catch {
      return null;
    }
  }

  async function tryBindCharacteristic(service, uuid, handler) {
    let characteristic;
    try {
      characteristic = await service.getCharacteristic(uuid);
    } catch {
      return false;
    }

    activeCharacteristics.push(characteristic);

    if (characteristic.properties.read) {
      try {
        const value = await characteristic.readValue();
        handler(value);
      } catch (err) {
        log(`Read ${hex(uuid)} failed: ${err.message}`);
      }
    }

    if (characteristic.properties.notify || characteristic.properties.indicate) {
      try {
        await characteristic.startNotifications();
        characteristic.addEventListener('characteristicvaluechanged', (event) => {
          handler(event.target.value);
        });
        log(`Subscribed to ${hex(uuid)} notifications.`);
      } catch (err) {
        log(`Notify ${hex(uuid)} failed: ${err.message}`);
      }
    }

    return true;
  }

  function handleEnvTemperature(dataView) {
    const raw = dataView.getInt16(0, true);
    updateTemperature(raw / 100);
  }

  function handleEnvHumidity(dataView) {
    const raw = dataView.getUint16(0, true);
    updateHumidity(raw / 100);
  }

  function handleThermometer(dataView) {
    const flags = dataView.getUint8(0);
    const value = readIeee11073Float(dataView, 1);
    const inFahrenheit = (flags & 0x01) !== 0;
    const celsius = inFahrenheit ? (value - 32) * (5 / 9) : value;
    updateTemperature(celsius);
  }

  function readIeee11073Float(dataView, offset) {
    const bytes = [
      dataView.getUint8(offset),
      dataView.getUint8(offset + 1),
      dataView.getUint8(offset + 2),
      dataView.getUint8(offset + 3),
    ];
    let mantissa = bytes[0] | (bytes[1] << 8) | (bytes[2] << 16);
    if (mantissa & 0x00800000) {
      mantissa = mantissa - 0x01000000;
    }
    let exponent = bytes[3];
    if (exponent > 127) exponent -= 256;
    return mantissa * Math.pow(10, exponent);
  }

  function updateTemperature(celsius) {
    temperatureEl.textContent = celsius.toFixed(2);
    stampUpdated();
  }

  function updateHumidity(percent) {
    humidityEl.textContent = percent.toFixed(2);
    stampUpdated();
  }

  function stampUpdated() {
    const now = new Date();
    lastUpdatedEl.textContent = `Updated ${now.toLocaleTimeString()}`;
  }

  async function onDisconnect() {
    if (!currentDevice) return;
    const name = currentDevice.name || currentDevice.id;
    try {
      if (currentDevice.gatt.connected) {
        currentDevice.gatt.disconnect();
      }
    } catch (err) {
      log(`Disconnect error: ${err.message}`);
    }
    resetConnectionState(name);
  }

  function onGattDisconnected(event) {
    const device = event.target;
    resetConnectionState(device.name || device.id);
  }

  function resetConnectionState(name) {
    log(`Disconnected from ${name}.`);
    setStatus('Disconnected', 'warn');
    connectedDeviceEl.textContent = 'Not connected';
    temperatureEl.textContent = '—';
    humidityEl.textContent = '—';
    lastUpdatedEl.textContent = '';
    disconnectBtn.disabled = true;

    if (currentDevice) {
      currentDevice.removeEventListener('gattserverdisconnected', onGattDisconnected);
    }
    currentDevice = null;
    currentServer = null;
    activeCharacteristics = [];

    deviceListEl.querySelectorAll('.device-item').forEach((li) => {
      const btn = li.querySelector('button');
      if (btn) {
        btn.disabled = false;
        btn.textContent = 'Connect';
      }
    });
  }

  function setStatus(text, kind = '') {
    statusEl.textContent = text;
    statusEl.className = 'status' + (kind ? ` ${kind}` : '');
  }

  function log(message) {
    const timestamp = new Date().toLocaleTimeString();
    logEl.textContent += `[${timestamp}] ${message}\n`;
    logEl.scrollTop = logEl.scrollHeight;
  }

  function hex(uuid) {
    return '0x' + uuid.toString(16).toUpperCase().padStart(4, '0');
  }
})();
