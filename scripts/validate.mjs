// Validate the Tanzhen project: sdk.version, project.json, per-board sdkconfig defaults, and preview images.
import { createHash } from "node:crypto";
import { readdir, readFile, stat } from "node:fs/promises";
import { extname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

export const repoRoot = resolve(fileURLToPath(new URL("..", import.meta.url)));
export const defaultRepoUrl = "https://github.com/esphub-ai/tanzhen";
export const projectSlug = "tanzhen";

export const slugPattern = /^[a-z0-9]+(?:-[a-z0-9]+)*$/;
export const uuidPattern =
  /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/i;
export const boardIdPattern = /^[a-z0-9]+(?:-[a-z0-9]+)*\/[a-z0-9]+(?:-[a-z0-9]+)*$/;
export const sdkTagPattern = /^v[0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z.-]+)?$/;
export const supportedSocs = new Set([
  "esp32", "esp32s2", "esp32s3", "esp32c2", "esp32c3", "esp32c5", "esp32c6", "esp32c61", "esp32h2", "esp32p4",
]);
const safeRelativePathPattern = /^[A-Za-z0-9._-]+(?:\/[A-Za-z0-9._-]+)*$/;
const dotSegmentPattern = /(^|\/)\.\.?(\/|$)/;

const allowedManifestKeys = new Set(["id", "name", "description", "boards", "images", "upstream", "tags", "author_id"]);
const allowedImageEntryKeys = new Set(["file", "is_cover"]);
const maxProjectImages = 10;
const maxImageBytes = 5 * 1024 * 1024;

const sha256 = (bytes) => createHash("sha256").update(bytes).digest("hex");

export function detectImageContentType(bytes, fileName = "") {
  if (!bytes || bytes.length < 12) return null;
  // RIFF....WEBP
  if (
    bytes[0] === 0x52 &&
    bytes[1] === 0x49 &&
    bytes[2] === 0x46 &&
    bytes[3] === 0x46 &&
    bytes[8] === 0x57 &&
    bytes[9] === 0x45 &&
    bytes[10] === 0x42 &&
    bytes[11] === 0x50
  ) {
    if (fileName && extname(fileName).toLowerCase() !== ".webp") return null;
    return "image/webp";
  }
  // PNG signature
  if (
    bytes[0] === 0x89 &&
    bytes[1] === 0x50 &&
    bytes[2] === 0x4e &&
    bytes[3] === 0x47 &&
    bytes[4] === 0x0d &&
    bytes[5] === 0x0a &&
    bytes[6] === 0x1a &&
    bytes[7] === 0x0a
  ) {
    if (fileName && extname(fileName).toLowerCase() !== ".png") return null;
    return "image/png";
  }
  // JPEG SOI
  if (bytes[0] === 0xff && bytes[1] === 0xd8 && bytes[2] === 0xff) {
    const ext = extname(fileName).toLowerCase();
    if (fileName && ext !== ".jpg" && ext !== ".jpeg") return null;
    return "image/jpeg";
  }
  return null;
}

export async function loadSdkVersion(root = repoRoot) {
  const raw = await readFile(join(root, "sdk.version"), "utf8");
  const tag = raw.trim().split(/\r?\n/, 1)[0]?.trim() ?? "";
  if (!sdkTagPattern.test(tag)) {
    throw Error(`Invalid sdk.version tag: ${JSON.stringify(tag)}`);
  }
  return { tag, version: tag.slice(1) };
}

async function fileExists(path) {
  try {
    return (await stat(path)).isFile();
  } catch {
    return false;
  }
}

export function parseSdkconfig(text) {
  const values = new Map();
  for (const line of text.split(/\r?\n/)) {
    const m = /^(CONFIG_[A-Z0-9_]+)=(.*)$/.exec(line.trim());
    if (m) values.set(m[1], m[2].replace(/^"(.*)"$/, "$1"));
  }
  return values;
}

async function loadKconfigBoardSymbols(root) {
  const text = await readFile(join(root, "components", "tanzhen", "Kconfig"), "utf8");
  return new Set([...text.matchAll(/^\s*config\s+(TANZHEN_BOARD_[A-Z0-9_]+)\s*$/gm)].map((m) => m[1]));
}

// boards/<vendor>/<board>/sdkconfig.defaults: CONFIG_IDF_TARGET, partition table and one TANZHEN_BOARD_* symbol.
export async function loadBoard(boardId, { root = repoRoot, boardSymbols } = {}) {
  if (!boardIdPattern.test(boardId)) throw Error(`Invalid board ID ${JSON.stringify(boardId)}`);
  const dir = join(root, "boards", ...boardId.split("/"));
  const defaultsPath = join(dir, "sdkconfig.defaults");
  if (!(await fileExists(defaultsPath))) throw Error(`${boardId}: missing boards/${boardId}/sdkconfig.defaults`);
  const config = parseSdkconfig(await readFile(defaultsPath, "utf8"));

  const soc = config.get("CONFIG_IDF_TARGET");
  if (!supportedSocs.has(soc)) throw Error(`${boardId}: CONFIG_IDF_TARGET must be a supported SoC (got ${soc})`);

  const partitions = config.get("CONFIG_PARTITION_TABLE_CUSTOM_FILENAME");
  if (!partitions || !safeRelativePathPattern.test(partitions) || dotSegmentPattern.test(partitions)) {
    throw Error(`${boardId}: CONFIG_PARTITION_TABLE_CUSTOM_FILENAME must be a relative path`);
  }
  if (!(await fileExists(join(root, partitions)))) throw Error(`${boardId}: missing partition table ${partitions}`);

  const selected = [...config.entries()].filter(([k, v]) => k.startsWith("CONFIG_TANZHEN_BOARD_") && v === "y");
  if (selected.length !== 1) throw Error(`${boardId}: select exactly one CONFIG_TANZHEN_BOARD_*=y`);
  const symbol = selected[0][0].slice("CONFIG_".length);
  const symbols = boardSymbols ?? (await loadKconfigBoardSymbols(root));
  if (!symbols.has(symbol)) throw Error(`${boardId}: ${symbol} is not defined in components/tanzhen/Kconfig`);

  // Without PSRAM the esphub.sh tunnel (EH_TUNNEL_CONFIG_NO_PSRAM) needs mbedTLS's private
  // internal-RAM pool and dynamic record buffers; the default allocator runs out of heap.
  const psram = config.get("CONFIG_SPIRAM") === "y";
  if (!psram) {
    for (const key of ["CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC", "CONFIG_MBEDTLS_DYNAMIC_BUFFER"]) {
      if (config.get(key) !== "y") throw Error(`${boardId}: boards without PSRAM must set ${key}=y`);
    }
  }

  return { id: boardId, dir, defaults: defaultsPath, soc, partitions, symbol, psram };
}

async function listBoardDirs(root) {
  const ids = [];
  let vendors = [];
  try {
    vendors = await readdir(join(root, "boards"), { withFileTypes: true });
  } catch {
    return ids;
  }
  for (const vendor of vendors.filter((e) => e.isDirectory())) {
    const boards = await readdir(join(root, "boards", vendor.name), { withFileTypes: true });
    for (const board of boards.filter((e) => e.isDirectory())) ids.push(`${vendor.name}/${board.name}`);
  }
  return ids.sort();
}

export async function loadProject({ root = repoRoot, allowMissingId = false } = {}) {
  const raw = JSON.parse(await readFile(join(root, "project.json"), "utf8"));
  if (!raw || typeof raw !== "object" || Array.isArray(raw)) throw Error("project.json must be a JSON object");
  for (const key of Object.keys(raw)) {
    if (!allowedManifestKeys.has(key)) throw Error(`unexpected key in project.json: ${key}`);
  }

  let id = null;
  if (raw.id !== undefined && raw.id !== null) {
    if (typeof raw.id !== "string" || !uuidPattern.test(raw.id)) throw Error("invalid project id");
    id = raw.id.toLowerCase();
  } else if (!allowMissingId) {
    throw Error("missing project id in project.json");
  }

  if (typeof raw.name !== "string" || raw.name.includes("\0")) throw Error("invalid name");
  const name = raw.name.trim();
  if (!name.length || name.length > 120) throw Error("name must be 1..120 characters");

  const description = raw.description === undefined ? "" : raw.description;
  if (typeof description !== "string" || description.includes("\0") || description.length > 4000) {
    throw Error("invalid description");
  }

  if (!Array.isArray(raw.boards) || raw.boards.length === 0) throw Error("boards must be a non-empty array");
  if (new Set(raw.boards).size !== raw.boards.length) throw Error("duplicate board ID in boards");
  const boardSymbols = await loadKconfigBoardSymbols(root);
  const boards = [];
  for (const boardId of raw.boards) {
    if (typeof boardId !== "string") throw Error(`invalid board ID ${JSON.stringify(boardId)}`);
    boards.push(await loadBoard(boardId, { root, boardSymbols }));
  }
  const declared = new Set(raw.boards);
  const stray = (await listBoardDirs(root)).filter((boardId) => !declared.has(boardId));
  if (stray.length) throw Error(`boards/ has directories not listed in project.json boards: ${stray.join(", ")}`);
  const symbolsInUse = new Set();
  for (const board of boards) {
    if (symbolsInUse.has(board.symbol)) throw Error(`${board.id}: ${board.symbol} is already used by another board`);
    symbolsInUse.add(board.symbol);
  }

  if (raw.upstream !== undefined && (typeof raw.upstream !== "string" || !raw.upstream.startsWith("https://"))) {
    throw Error("upstream must be an https:// URL");
  }

  if (!(await fileExists(join(root, "main", "main.cpp"))) && !(await fileExists(join(root, "main", "main.c")))) {
    throw Error("missing main/main.cpp or main/main.c");
  }

  let images;
  if (raw.images !== undefined) {
    if (!Array.isArray(raw.images) || raw.images.length > maxProjectImages) {
      throw Error(`images must be an array of at most ${maxProjectImages} entries`);
    }
    images = [];
    const seenSha = new Set();
    let coverCount = 0;
    for (let i = 0; i < raw.images.length; i++) {
      const entry = raw.images[i];
      if (!entry || typeof entry !== "object" || Array.isArray(entry)) throw Error(`invalid images[${i}]`);
      for (const key of Object.keys(entry)) {
        if (!allowedImageEntryKeys.has(key)) throw Error(`unexpected key images[${i}].${key}`);
      }
      if (typeof entry.file !== "string" || !safeRelativePathPattern.test(entry.file) || dotSegmentPattern.test(entry.file)) {
        throw Error(`invalid images[${i}].file`);
      }
      const isCover = entry.is_cover === undefined ? false : entry.is_cover;
      if (typeof isCover !== "boolean") throw Error(`invalid images[${i}].is_cover`);
      if (isCover) coverCount++;
      const imgPath = join(root, entry.file);
      const bytes = await readFile(imgPath);
      if (bytes.length < 1 || bytes.length > maxImageBytes) throw Error(`images[${i}] exceeds 5 MiB limit or is empty`);
      const contentType = detectImageContentType(bytes, entry.file);
      if (!contentType) throw Error(`images[${i}] (${entry.file}) is not a valid WebP, PNG, or JPEG`);
      const hash = sha256(bytes);
      if (seenSha.has(hash)) throw Error(`duplicate image content at images[${i}]`);
      seenSha.add(hash);
      images.push({ file: entry.file, path: imgPath, is_cover: isCover, content_type: contentType, size: bytes.length, sha256: hash });
    }
    if (coverCount > 1) throw Error("at most one image may set is_cover: true");
  }

  let tags;
  if (raw.tags !== undefined) {
    if (!Array.isArray(raw.tags) || raw.tags.length > 10) throw Error("Invalid tags");
    tags = [];
    for (const tag of raw.tags) {
      if (typeof tag !== "string" || !slugPattern.test(tag) || tag.length > 32) throw Error(`Invalid tag ${JSON.stringify(tag)}`);
      if (!tags.includes(tag)) tags.push(tag);
    }
  }

  let author_id;
  if (raw.author_id !== undefined) {
    if (raw.author_id !== null && (typeof raw.author_id !== "string" || !slugPattern.test(raw.author_id) || raw.author_id.length > 64)) {
      throw Error("Invalid author_id");
    }
    author_id = raw.author_id;
  }

  return {
    slug: projectSlug,
    dir: root,
    repo_path: null, // project lives at the repository root
    id,
    name,
    description,
    boards: boards.map((b) => b.id),
    boardConfigs: boards,
    upstream: raw.upstream ?? null,
    ...(tags !== undefined ? { tags } : {}),
    ...(author_id !== undefined ? { author_id } : {}),
    images,
  };
}

export async function validateRepo({ root = repoRoot, allowMissingId = false } = {}) {
  const sdk = await loadSdkVersion(root);
  const project = await loadProject({ root, allowMissingId });
  return { sdk, project };
}

if (process.argv[1] && resolve(process.argv[1]) === fileURLToPath(import.meta.url)) {
  const { sdk, project } = await validateRepo();
  console.log(
    `Validated ${project.name} (sdk ${sdk.tag}): ${project.boardConfigs.map((b) => `${b.id} [${b.soc}]`).join(", ")}`,
  );
}
