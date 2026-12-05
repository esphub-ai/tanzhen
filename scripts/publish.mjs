// Publish Tanzhen metadata and per-board firmware releases to EspHub via personal API Key (/v1/*):
//   - sync:     GET /v1/projects/:id -> POST /v1/uploads (new images) -> PUT /v1/projects/:id
//   - release:  validate app.bin -> POST /v1/uploads -> PUT R2 -> POST /v1/projects/:id/releases
import { createHash } from "node:crypto";
import { readFile } from "node:fs/promises";
import { join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { boardIdPattern, defaultRepoUrl, uuidPattern, validateRepo } from "./validate.mjs";
import { versionPattern } from "./plan.mjs";

export const defaultEspHubApiUrl = "https://api.esphub.ai";

const sha256Pattern = /^[0-9a-f]{64}$/;
const revisionPattern = /^[0-9a-f]{40}$/;
const maxAppBytes = 16 * 1024 * 1024;
const chipIdBySoc = {
  esp32: 0,
  esp32s2: 2,
  esp32c3: 5,
  esp32s3: 9,
  esp32c2: 12,
  esp32c6: 13,
  esp32h2: 16,
  esp32p4: 18,
  esp32c61: 20,
  esp32c5: 23,
};

const sha256 = (bytes) => createHash("sha256").update(bytes).digest("hex");

function trimTrailingSlash(url) {
  return url.replace(/\/+$/, "");
}

function readCString(bytes, start, end) {
  let limit = start;
  while (limit < end && bytes[limit] !== 0) limit++;
  return Buffer.from(bytes.subarray(start, limit)).toString("ascii");
}

async function fetchWithRetry(fetchImpl, url, init, { attempts = 3 } = {}) {
  let lastError;
  for (let attempt = 1; attempt <= attempts; attempt++) {
    try {
      const response = await fetchImpl(url, init);
      if (response.status >= 500 && response.status < 600 && attempt < attempts) {
        await new Promise((r) => setTimeout(r, 500 * attempt));
        continue;
      }
      return response;
    } catch (error) {
      lastError = error;
      if (attempt < attempts) {
        await new Promise((r) => setTimeout(r, 500 * attempt));
        continue;
      }
    }
  }
  throw lastError;
}

async function readErrorSummary(response) {
  const text = await response.text().catch(() => "");
  return text ? `${response.status} ${text.slice(0, 300)}` : String(response.status);
}

// Parse ESP32 image header and esp_app_desc_t directly from app.bin bytes.
export function parseAppImageHeader(bytes) {
  if (!bytes || bytes.length < 288) {
    throw Error("ESP app image too small");
  }
  if (bytes[0] !== 0xe9) {
    throw Error(`Invalid ESP image magic: 0x${bytes[0].toString(16)}`);
  }
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const chipId = view.getUint16(12, true);
  const appDescMagic = view.getUint32(32, true);
  if (appDescMagic !== 0xabcd5432) {
    throw Error(`Invalid esp_app_desc_t magic: 0x${appDescMagic.toString(16)}`);
  }
  const version = readCString(bytes, 48, 80);
  const projectName = readCString(bytes, 80, 112);
  const idfRaw = readCString(bytes, 144, 176);
  const idfVersion = idfRaw.startsWith("v") ? idfRaw.slice(1) : idfRaw;
  const elfSha256 = Buffer.from(bytes.subarray(176, 208)).toString("hex");
  if (/^0+$/.test(elfSha256)) {
    throw Error("App image has empty app_elf_sha256");
  }
  return { chipId, version, projectName, idfVersion, elfSha256 };
}

export function validateReleaseBuild(descriptor, appBytes) {
  if (!descriptor || typeof descriptor !== "object") {
    throw Error("Missing build descriptor");
  }
  const { project_id, board_id, soc, version, sdk_version, idf_version, source_revision, app } =
    descriptor;
  if (typeof project_id !== "string" || !uuidPattern.test(project_id)) {
    throw Error(`Invalid project_id in build.json: ${JSON.stringify(project_id)}`);
  }
  if (typeof board_id !== "string" || !boardIdPattern.test(board_id)) {
    throw Error(`Invalid board_id in build.json: ${JSON.stringify(board_id)}`);
  }
  if (!Object.hasOwn(chipIdBySoc, soc)) {
    throw Error(`Unsupported soc in build.json: ${JSON.stringify(soc)}`);
  }
  if (typeof version !== "string" || !versionPattern.test(version)) {
    throw Error(`Invalid version in build.json: ${JSON.stringify(version)}`);
  }
  if (typeof sdk_version !== "string" || !sdk_version.trim()) {
    throw Error("Missing sdk_version in build.json");
  }
  if (idf_version !== undefined && idf_version !== null && typeof idf_version !== "string") {
    throw Error("Invalid idf_version in build.json");
  }
  if (
    source_revision !== undefined &&
    source_revision !== null &&
    (typeof source_revision !== "string" || !revisionPattern.test(source_revision))
  ) {
    throw Error(`Invalid source_revision in build.json: ${JSON.stringify(source_revision)}`);
  }
  if (!appBytes?.length || appBytes.length > maxAppBytes) {
    throw Error(`Invalid app.bin size: ${appBytes?.length ?? 0}`);
  }
  const actualSha = sha256(appBytes);
  if (!app || app.size !== appBytes.length || app.sha256 !== actualSha) {
    throw Error("app.bin does not match size or sha256 in build.json");
  }
  if (!sha256Pattern.test(app.sha256)) {
    throw Error("Invalid app.sha256");
  }
  const header = parseAppImageHeader(appBytes);
  if (header.chipId !== chipIdBySoc[soc]) {
    throw Error(`app.bin chip_id ${header.chipId} does not match ${soc} (${chipIdBySoc[soc]})`);
  }
  if (app.elf_sha256 && app.elf_sha256 !== header.elfSha256) {
    throw Error("app.elf_sha256 does not match app.bin header");
  }

  return {
    project_id: project_id.toLowerCase(),
    board_id,
    version,
    sdk_version: sdk_version.trim(),
    idf_version: (idf_version ?? header.idfVersion) || null,
    source_revision: source_revision ?? null,
    app: {
      size: appBytes.length,
      sha256: actualSha,
      elf_sha256: header.elfSha256,
    },
  };
}

function authHeaders(apiKey) {
  if (!apiKey) throw Error("Missing ESPHUB_API_KEY");
  return {
    Authorization: `Bearer ${apiKey}`,
    "Content-Type": "application/json",
  };
}

export async function requestUserUploads({
  apiUrl = defaultEspHubApiUrl,
  apiKey,
  files,
  fetchImpl = globalThis.fetch,
}) {
  const url = `${trimTrailingSlash(apiUrl)}/v1/uploads`;
  const response = await fetchWithRetry(fetchImpl, url, {
    method: "POST",
    headers: authHeaders(apiKey),
    body: JSON.stringify({ files }),
  });
  if (!response.ok) {
    throw Error(`POST /v1/uploads failed: ${await readErrorSummary(response)}`);
  }
  const body = await response.json();
  if (!Array.isArray(body?.uploads) || body.uploads.length !== files.length) {
    throw Error(`Expected ${files.length} upload slots from /v1/uploads`);
  }
  return body.uploads;
}

export async function uploadStagedFile({ upload, bytes, fetchImpl = globalThis.fetch }) {
  const method = upload.method || "PUT";
  const headers = { ...(upload.headers || {}) };
  const response = await fetchWithRetry(fetchImpl, upload.url, {
    method,
    headers,
    body: bytes,
  });
  if (!response.ok) {
    throw Error(`Staging upload ${upload.id} failed: ${await readErrorSummary(response)}`);
  }
}

export async function getOwnedProject({
  apiUrl = defaultEspHubApiUrl,
  apiKey,
  projectId,
  fetchImpl = globalThis.fetch,
}) {
  const url = `${trimTrailingSlash(apiUrl)}/v1/projects/${encodeURIComponent(projectId)}`;
  const response = await fetchWithRetry(fetchImpl, url, {
    method: "GET",
    headers: { Authorization: `Bearer ${apiKey}` },
  });
  if (!response.ok) {
    throw Error(`GET /v1/projects/${projectId} failed: ${await readErrorSummary(response)}`);
  }
  return await response.json();
}

export async function syncProjectMetadata({
  project,
  repoUrl = defaultRepoUrl,
  apiUrl = defaultEspHubApiUrl,
  apiKey,
  fetchImpl = globalThis.fetch,
}) {
  if (!project.id) throw Error(`${project.slug}: missing project id`);
  const payload = {
    name: project.name,
    description: project.description,
    repo_url: repoUrl,
    repo_path: project.repo_path,
    ...(project.upstream !== undefined ? { upstream_url: project.upstream } : {}),
    ...(project.tags !== undefined ? { tags: project.tags } : {}),
    ...(project.author_id !== undefined ? { author_id: project.author_id } : {}),
  };

  if (project.images !== undefined) {
    const existing = await getOwnedProject({
      apiUrl,
      apiKey,
      projectId: project.id,
      fetchImpl,
    });
    const existingBySha = new Map((existing.images || []).map((img) => [img.sha256, img]));
    const toUpload = [];
    for (const img of project.images) {
      if (!existingBySha.has(img.sha256)) {
        toUpload.push(img);
      }
    }
    const uploadedBySha = new Map();
    if (toUpload.length > 0) {
      const slots = await requestUserUploads({
        apiUrl,
        apiKey,
        files: toUpload.map((img) => ({
          size: img.size,
          content_type: img.content_type,
        })),
        fetchImpl,
      });
      for (let i = 0; i < toUpload.length; i++) {
        const img = toUpload[i];
        const bytes = await readFile(img.path);
        await uploadStagedFile({ upload: slots[i], bytes, fetchImpl });
        uploadedBySha.set(img.sha256, slots[i].id);
      }
    }
    payload.images = project.images.map((img) => {
      const uploadId = uploadedBySha.get(img.sha256);
      if (uploadId) {
        return {
          upload_id: uploadId,
          sha256: img.sha256,
          size: img.size,
          content_type: img.content_type,
          is_cover: img.is_cover,
        };
      }
      return {
        sha256: img.sha256,
        is_cover: img.is_cover,
      };
    });
  }

  const url = `${trimTrailingSlash(apiUrl)}/v1/projects/${encodeURIComponent(project.id)}`;
  const response = await fetchWithRetry(fetchImpl, url, {
    method: "PUT",
    headers: authHeaders(apiKey),
    body: JSON.stringify(payload),
  });
  if (!response.ok) {
    throw Error(`PUT /v1/projects/${project.id} failed: ${await readErrorSummary(response)}`);
  }
  return await response.json();
}

export async function publishReleaseDir({
  dir,
  apiUrl = defaultEspHubApiUrl,
  apiKey,
  promote = true,
  fetchImpl = globalThis.fetch,
}) {
  const descriptor = JSON.parse(await readFile(join(dir, "build.json"), "utf8"));
  const appFile = descriptor?.app?.file || "app.bin";
  const appBytes = await readFile(join(dir, appFile));
  const validated = validateReleaseBuild(descriptor, appBytes);

  const [upload] = await requestUserUploads({
    apiUrl,
    apiKey,
    files: [{ size: validated.app.size, content_type: "application/octet-stream" }],
    fetchImpl,
  });
  await uploadStagedFile({ upload, bytes: appBytes, fetchImpl });

  const body = {
    board_id: validated.board_id,
    version: validated.version,
    sdk_version: validated.sdk_version,
    ...(validated.idf_version ? { idf_version: validated.idf_version } : {}),
    ...(validated.source_revision ? { source_revision: validated.source_revision } : {}),
    promote: Boolean(promote),
    app: {
      upload_id: upload.id,
      size: validated.app.size,
      sha256: validated.app.sha256,
      elf_sha256: validated.app.elf_sha256,
    },
  };
  const url = `${trimTrailingSlash(apiUrl)}/v1/projects/${encodeURIComponent(validated.project_id)}/releases`;
  const response = await fetchWithRetry(fetchImpl, url, {
    method: "POST",
    headers: authHeaders(apiKey),
    body: JSON.stringify(body),
  });
  if (response.status !== 200 && response.status !== 201) {
    throw Error(
      `POST /v1/projects/${validated.project_id}/releases failed: ${await readErrorSummary(response)}`,
    );
  }
  return { status: response.status, body: await response.json() };
}

function parseArgs(argv) {
  const [command, ...rest] = argv;
  const flags = {};
  const positional = [];
  for (let i = 0; i < rest.length; i++) {
    const arg = rest[i];
    if (arg === "--all") {
      flags.all = true;
    } else if (arg.startsWith("--")) {
      const key = arg.slice(2);
      const val = rest[++i];
      if (val === undefined) throw Error("Missing value for --" + key);
      flags[key] = val;
    } else {
      positional.push(arg);
    }
  }
  return { command, flags, positional };
}

if (process.argv[1] && resolve(process.argv[1]) === fileURLToPath(import.meta.url)) {
  const { command, flags, positional } = parseArgs(process.argv.slice(2));
  const apiKey = process.env.ESPHUB_API_KEY?.trim();
  const apiUrl = process.env.ESPHUB_API_URL?.trim() || defaultEspHubApiUrl;
  const repoUrl = process.env.ESPHUB_REPO_URL?.trim() || defaultRepoUrl;

  if (command === "sync") {
    const { project } = await validateRepo();
    const updated = await syncProjectMetadata({ project, repoUrl, apiUrl, apiKey });
    console.log(`synced ${project.slug} (${updated.id}): ${updated.name}`);
  } else if (command === "release") {
    const dir = flags.dir || positional[0];
    if (!dir) {
      throw Error("Usage: publish.mjs release --dir <dist-board-dir> [--promote true|false]");
    }
    const promote = flags.promote !== "false";
    const { status, body } = await publishReleaseDir({ dir, apiUrl, apiKey, promote });
    const verb = status === 201 ? "created" : "matched";
    console.log(
      `release ${body.project_id} ${body.board_id} ${body.version}: ${verb} (${status}, promoted=${body.promoted})`,
    );
  } else {
    throw Error("Expected command: sync | release");
  }
}
