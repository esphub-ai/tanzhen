// Plan which Tanzhen board builds to run and whether to sync metadata / publish in GitHub Actions.
import { execFileSync } from "node:child_process";
import { appendFileSync } from "node:fs";
import { resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { repoRoot, validateRepo } from "./validate.mjs";

export const versionPattern =
  /^([0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.-]+)?|[0-9a-f]{7,40})$/;

const firmwareFiles = new Set([
  "CMakeLists.txt",
  "sdkconfig.defaults",
  "sdk.version",
  "scripts/build.py",
  ".github/workflows/firmware.yml",
]);
const firmwarePrefixes = ["main/", "components/", "boards/", "partitions/"];
const metadataFiles = new Set(["project.json"]);
const metadataPrefixes = ["images/"];

export const isFirmwareInput = (file) => firmwareFiles.has(file) || firmwarePrefixes.some((p) => file.startsWith(p));
export const isMetadataInput = (file) => metadataFiles.has(file) || metadataPrefixes.some((p) => file.startsWith(p));

export function resolveVersion({ refType, refName, sha, manualVersion }) {
  if (manualVersion) {
    const trimmed = manualVersion.trim();
    if (!versionPattern.test(trimmed)) {
      throw Error(`Invalid version override: ${JSON.stringify(trimmed)}`);
    }
    return trimmed;
  }
  if (refType === "tag" && typeof refName === "string" && refName.startsWith("v")) {
    const candidate = refName.slice(1);
    if (!versionPattern.test(candidate)) {
      throw Error(`Invalid release tag version: ${JSON.stringify(refName)}`);
    }
    return candidate;
  }
  const normalizedSha = (sha || "").trim().toLowerCase();
  if (!/^[0-9a-f]{7,40}$/.test(normalizedSha)) {
    throw Error(`Invalid commit SHA: ${JSON.stringify(sha)}`);
  }
  return normalizedSha.slice(0, 12);
}

export function planBuilds({
  boards,
  changedFiles = null,
  eventName = "push",
  refType = "branch",
  refName = "main",
  sha = "",
  manualBoard = "",
  manualVersion = "",
  manualPublish = true,
  manualPromote = true,
}) {
  const version = resolveVersion({ refType, refName, sha, manualVersion });
  const isTag = refType === "tag" && typeof refName === "string" && refName.startsWith("v");
  const boardFilter = manualBoard ? manualBoard.trim() : "";
  if (boardFilter && !boards.includes(boardFilter)) {
    throw Error(`Unknown board ID: ${boardFilter}`);
  }

  const everything = eventName === "workflow_dispatch" || isTag || changedFiles === null;
  const build = everything || changedFiles.some(isFirmwareInput);
  const syncMetadata = everything || changedFiles.some(isMetadataInput);
  const buildTargets = build ? (boardFilter ? [boardFilter] : [...boards].sort()) : [];

  const publish =
    eventName === "workflow_dispatch"
      ? Boolean(manualPublish)
      : eventName === "push" && (refName === "main" || isTag);
  const promote = eventName === "workflow_dispatch" ? Boolean(manualPromote) : publish;

  return { version, buildTargets, syncMetadata, publish, promote };
}

function detectChangedFiles(eventName, baseSha, headSha) {
  if (eventName === "workflow_dispatch") return null;
  if (!baseSha || /^0+$/.test(baseSha)) return null;
  try {
    const output = execFileSync("git", ["-C", repoRoot, "diff", "--name-only", baseSha, headSha || "HEAD"], {
      encoding: "utf8",
    });
    return output
      .split(/\r?\n/)
      .map((line) => line.trim())
      .filter(Boolean);
  } catch {
    return null;
  }
}

if (process.argv[1] && resolve(process.argv[1]) === fileURLToPath(import.meta.url)) {
  const { sdk, project } = await validateRepo();
  const eventName = process.env.GITHUB_EVENT_NAME || "push";
  const sha = process.env.GITHUB_SHA || "";
  const plan = planBuilds({
    boards: project.boards,
    changedFiles: detectChangedFiles(eventName, process.env.BASE_SHA || "", sha),
    eventName,
    refType: process.env.GITHUB_REF_TYPE || "branch",
    refName: process.env.GITHUB_REF_NAME || "main",
    sha,
    manualBoard: process.env.INPUT_BOARD || "",
    manualVersion: process.env.INPUT_VERSION || "",
    manualPublish: process.env.INPUT_PUBLISH !== "false",
    manualPromote: process.env.INPUT_PROMOTE !== "false",
  });

  const outputs = {
    sdk_tag: sdk.tag,
    version: plan.version,
    targets: JSON.stringify(plan.buildTargets),
    sync_metadata: String(plan.syncMetadata),
    publish: String(plan.publish),
    promote: String(plan.promote),
  };
  if (process.env.GITHUB_OUTPUT) {
    appendFileSync(process.env.GITHUB_OUTPUT, Object.entries(outputs).map(([k, v]) => `${k}=${v}\n`).join(""));
  }
  console.log(JSON.stringify(plan, null, 2));
}
