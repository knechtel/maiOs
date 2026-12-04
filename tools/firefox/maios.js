// Spawn content processes on demand to stay within the maiOs task table.
pref("dom.ipc.processPrelaunch.enabled", false);

// Skip the first-run Terms of Use / onboarding modal. It never finishes
// rendering on maiOs and leaves the window frozen behind a grey overlay.
// Same switches Firefox's own automation (Marionette) uses.
pref("browser.preonboarding.enabled", false);
pref("termsofuse.bypassNotification", true);
pref("datareporting.policy.dataSubmissionPolicyBypassNotification", true);
pref("datareporting.policy.dataSubmissionEnabled", false);
pref("datareporting.healthreport.uploadEnabled", false);
pref("datareporting.usage.uploadEnabled", false);
pref("toolkit.telemetry.reportingpolicy.firstRun", false);

// No welcome tab, what's-new page or default-browser prompt at startup.
pref("browser.aboutwelcome.enabled", false);
pref("startup.homepage_welcome_url", "about:blank");
pref("startup.homepage_welcome_url.additional", "");
pref("browser.startup.homepage_override.mstone", "ignore");
pref("browser.shell.checkDefaultBrowser", false);
pref("app.normandy.enabled", false);

// maiOs ext4 writes are synchronous and run with interrupts masked; heavy
// profile I/O starves the Wayland compositor so clicks and keys stop arriving.
// Keep Firefox's background disk writes to a minimum.
pref("browser.cache.disk.enable", false);
pref("browser.cache.memory.enable", true);
pref("browser.sessionstore.resume_from_crash", false);
pref("browser.sessionstore.interval", 3600000);
pref("browser.safebrowsing.malware.enabled", false);
pref("browser.safebrowsing.phishing.enabled", false);
pref("browser.safebrowsing.downloads.enabled", false);
pref("browser.safebrowsing.blockedURIs.enabled", false);
pref("browser.safebrowsing.update.enabled", false);
pref("toolkit.telemetry.enabled", false);
pref("toolkit.telemetry.unified", false);
pref("toolkit.telemetry.archive.enabled", false);
pref("media.gmp-manager.updateEnabled", false);
pref("media.gmp-gmpopenh264.enabled", false);
pref("media.gmp-widevinecdm.enabled", false);
pref("network.predictor.enabled", false);
pref("network.prefetch-next", false);
pref("extensions.update.enabled", false);
pref("extensions.getAddons.cache.enabled", false);
pref("app.update.auto", false);
pref("browser.region.update.enabled", false);
pref("browser.newtabpage.enabled", false);
pref("browser.startup.homepage", "about:blank");
pref("browser.newtabpage.activity-stream.feeds.topsites", false);
pref("browser.newtabpage.activity-stream.feeds.section.topstories", false);
pref("browser.newtabpage.activity-stream.feeds.snippets", false);

// maiOs networking is IPv4 TCP/UDP only: resolve A records, skip QUIC and DoH.
pref("network.dns.disableIPv6", true);
pref("network.http.http3.enable", false);
pref("network.trr.mode", 5);
pref("network.captive-portal-service.enabled", false);
pref("network.connectivity-service.enabled", false);

// Every Linux thread is a maiOs kernel task (MAIOS_TASK_LIMIT). Firefox's
// per-site processes each start dozens of threads; past the limit clone()
// fails and new processes crash. Keep the process and thread count small.
pref("fission.autostart", false);
pref("dom.ipc.processCount", 2);
pref("dom.ipc.processCount.webIsolated", 1);
pref("extensions.webextensions.remote", false);
pref("browser.tabs.remote.separatePrivilegedContentProcess", false);
pref("browser.tabs.remote.separatePrivilegedMozillaWebContentProcess", false);
pref("media.rdd-process.enabled", false);
pref("media.utility-process.enabled", false);
pref("layout.css.stylo-threads", 2);
pref("image.multithreaded_decoding.limit", 1);
