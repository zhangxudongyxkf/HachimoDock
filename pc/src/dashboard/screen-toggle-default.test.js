import test from "node:test";
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import {
  DEVICE_BUTTON_CONFIG_MODEL_VERSION,
  DEVICE_BUTTON_CONFIG_STORAGE_KEY,
} from "../component-center/button-config.js";
import { decodeBluetoothShortcut } from "../lib/bluetooth-shortcut.js";

const dashboard = readFileSync(new URL("../DeviceDashboard.jsx", import.meta.url), "utf8");
// Exercise the production schema without mounting React or touching storage.
const code = dashboard
  .slice(
    dashboard.indexOf("export const VOICE_CONFIG_STORAGE_KEY"),
    dashboard.indexOf("export function mergeBoardButtonConfig"),
  )
  .replaceAll("export ", "");

function schema() {
  return new Function(
    "DEVICE_BUTTON_CONFIG_MODEL_VERSION",
    "DEVICE_BUTTON_CONFIG_STORAGE_KEY",
    "decodeBluetoothShortcut",
    "navigator",
    `${code}\nreturn { normalizeVoiceConfig, buildBoardButtonConfigBindings };`,
  )(
    DEVICE_BUTTON_CONFIG_MODEL_VERSION,
    DEVICE_BUTTON_CONFIG_STORAGE_KEY,
    decodeBluetoothShortcut,
    { platform: "Win32" },
  );
}

test("stored v10 centre-long default migrates to the screen toggle", () => {
  const { normalizeVoiceConfig, buildBoardButtonConfigBindings } = schema();
  const migrated = normalizeVoiceConfig({
    buttonModelVersion: 10,
    buttonActions: { p4_encoder_long: "disabled" },
  });

  assert.equal(migrated.buttonModelVersion, 11);
  assert.equal(migrated.buttonActions.p4_encoder_long, "screen_toggle");
  const bindings = buildBoardButtonConfigBindings(
    migrated.buttonActions,
    migrated.buttonValues,
    "esp-p4",
    migrated.enabled,
  );
  assert.equal(
    bindings.find((binding) => binding.event === "button.encoder.long_press")?.action,
    "screen_toggle",
  );
});

test("an explicit custom centre-long mapping survives the v11 migration", () => {
  const { normalizeVoiceConfig } = schema();
  const remapped = normalizeVoiceConfig({
    buttonModelVersion: 10,
    buttonActions: { p4_encoder_long: "nav_left" },
  });
  assert.equal(remapped.buttonActions.p4_encoder_long, "nav_left");
});
