const { randomUUID } = require('node:crypto');
const { PostHog } = require('posthog-node');
const { projectToken, host } = require('./analytics-config.json');

const sessionId = randomUUID();
let client;

function trackUsage(event, appVersion) {
  try {
    client ??= new PostHog(projectToken, {
      host, flushAt: 1, disableGeoip: true,
    });
    client.capture({
      distinctId: sessionId,
      event,
      properties: { app_version: appVersion, $process_person_profile: false },
    });
  } catch {
    // Analytics is optional and must never interrupt the stream.
  }
}

module.exports = { trackUsage };
