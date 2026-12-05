import assert from "node:assert/strict";
import { createHash, randomUUID } from "node:crypto";
import { cp, mkdtemp, mkdir, readFile, rm, writeFile } from "node:fs/promises";
import http from "node:http";
import { tmpdir } from "node:os";
import { join } from "node:path";
import test from "node:test";
import { isFirmwareInput, isMetadataInput, planBuilds } from "../scripts/plan.mjs";
import {
  parseAppImageHeader,
  publishReleaseDir,
  syncProjectMetadata,
  validateReleaseBuild,
} from "../scripts/publish.mjs";
import { defaultRepoUrl, detectImageContentType, loadBoard, repoRoot, validateRepo } from "../scripts/validate.mjs";

const sha256 = (bytes) => createHash("sha256").update(bytes).digest("hex");

function makeFakeAppBin({ chipId = 9, projectName = "tanzhen", elfShaHex = "ab".repeat(32) } = {}) {
  const buf = Buffer.alloc(352, 0);
  buf[0] = 0xe9;
  buf.writeUInt16LE(chipId, 12);
  buf.writeUInt32LE(0xabcd5432, 32);
  buf.write("abcdef123456", 48, 32, "ascii");
  buf.write(projectName, 80, 32, "ascii");
  buf.write("v5.5.4", 144, 32, "ascii");
  Buffer.from(elfShaHex, "hex").copy(buf, 176);
  buf.fill(0x42, 288);
  return buf;
}

function makeFakeWebp(payload) {
  const body = Buffer.from(payload, "utf8");
  const buf = Buffer.alloc(12 + body.length);
  buf.write("RIFF", 0, "ascii");
  buf.writeUInt32LE(4 + body.length, 4);
  buf.write("WEBP", 8, "ascii");
  body.copy(buf, 12);
  return buf;
}

async function copyRepo() {
  const work = await mkdtemp(join(tmpdir(), "tanzhen-repo-"));
  for (const name of ["project.json", "sdk.version", "main", "components", "boards", "partitions", "images"]) {
    await cp(join(repoRoot, name), join(work, name), { recursive: true });
  }
  return work;
}

test("repository validates: root project, boards and their sdkconfig defaults", async () => {
  const { sdk, project } = await validateRepo();
  assert.match(sdk.tag, /^v\d+\.\d+\.\d+/);
  assert.equal(project.id, "847fb112-f69c-477e-be74-241b775988c9");
  assert.equal(project.name, "Tanzhen");
  assert.equal(project.repo_path, null);
  assert.deepEqual(project.boards, ["m5stack/sticks3", "m5stack/cardputer-adv", "seeed-studio/xiao-esp32-s3"]);
  for (const board of project.boardConfigs) {
    assert.equal(board.soc, "esp32s3");
    assert.equal(board.partitions, "partitions/8mb.csv");
    assert.match(board.symbol, /^TANZHEN_BOARD_/);
  }
  assert.deepEqual(
    Object.fromEntries(project.boardConfigs.map((b) => [b.id, b.psram])),
    { "m5stack/sticks3": true, "m5stack/cardputer-adv": false, "seeed-studio/xiao-esp32-s3": true },
  );
  assert.equal(project.images.filter((img) => img.is_cover).length, 1);
});

test("validation rejects undeclared board dirs, missing board config and unknown Kconfig symbols", async () => {
  const work = await copyRepo();
  try {
    await mkdir(join(work, "boards", "acme", "widget"), { recursive: true });
    await writeFile(join(work, "boards", "acme", "widget", "sdkconfig.defaults"), 'CONFIG_IDF_TARGET="esp32s3"\n');
    await assert.rejects(validateRepo({ root: work }), /not listed in project\.json boards: acme\/widget/);

    const manifest = JSON.parse(await readFile(join(work, "project.json"), "utf8"));
    manifest.boards.push("acme/widget");
    await writeFile(join(work, "project.json"), JSON.stringify(manifest));
    await assert.rejects(validateRepo({ root: work }), /partition|CONFIG_PARTITION_TABLE_CUSTOM_FILENAME/);

    await writeFile(
      join(work, "boards", "acme", "widget", "sdkconfig.defaults"),
      'CONFIG_IDF_TARGET="esp32s3"\nCONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions/8mb.csv"\nCONFIG_TANZHEN_BOARD_WIDGET=y\n',
    );
    await assert.rejects(validateRepo({ root: work }), /TANZHEN_BOARD_WIDGET is not defined/);

    const cardputer = join(work, "boards", "m5stack", "cardputer-adv", "sdkconfig.defaults");
    const cardputerDefaults = await readFile(cardputer, "utf8");
    await writeFile(cardputer, cardputerDefaults.replace("CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC=y\n", ""));
    await assert.rejects(
      loadBoard("m5stack/cardputer-adv", { root: work }),
      /without PSRAM must set CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC=y/,
    );
    await writeFile(cardputer, cardputerDefaults);

    manifest.boards.push("acme/missing");
    await writeFile(join(work, "project.json"), JSON.stringify(manifest));
    await assert.rejects(validateRepo({ root: work }), /missing boards\/acme\/missing\/sdkconfig\.defaults|is not defined/);
  } finally {
    await rm(work, { recursive: true, force: true });
  }
});

test("planBuilds: firmware edits build every board, metadata edits only sync, docs do nothing", () => {
  const boards = ["seeed-studio/xiao-esp32-s3", "m5stack/sticks3"];
  const sha = "a".repeat(40);

  const initial = planBuilds({ boards, changedFiles: null, sha });
  assert.equal(initial.version, "a".repeat(12));
  assert.deepEqual(initial.buildTargets, ["m5stack/sticks3", "seeed-studio/xiao-esp32-s3"]);
  assert.equal(initial.syncMetadata, true);
  assert.equal(initial.publish, true);

  const code = planBuilds({ boards, changedFiles: ["components/tanzhen/probe_app.c"], eventName: "pull_request", sha });
  assert.equal(code.buildTargets.length, 2);
  assert.equal(code.syncMetadata, false);
  assert.equal(code.publish, false);

  const meta = planBuilds({ boards, changedFiles: ["project.json", "images/cover.png"], sha });
  assert.deepEqual(meta.buildTargets, []);
  assert.equal(meta.syncMetadata, true);
  assert.equal(meta.publish, true);

  const docs = planBuilds({ boards, changedFiles: ["README.md", "tests/tanzhen.test.js"], sha });
  assert.deepEqual(docs.buildTargets, []);
  assert.equal(docs.syncMetadata, false);

  const filtered = planBuilds({ boards, eventName: "workflow_dispatch", manualBoard: "seeed-studio/xiao-esp32-s3", sha });
  assert.deepEqual(filtered.buildTargets, ["seeed-studio/xiao-esp32-s3"]);
  assert.throws(() => planBuilds({ boards, eventName: "workflow_dispatch", manualBoard: "acme/widget", sha }), /Unknown board/);

  const tagged = planBuilds({ boards, changedFiles: ["README.md"], refType: "tag", refName: "v1.2.3", sha });
  assert.equal(tagged.version, "1.2.3");
  assert.equal(tagged.buildTargets.length, 2);

  for (const file of ["CMakeLists.txt", "sdkconfig.defaults", "sdk.version", "main/main.cpp", "boards/m5stack/sticks3/sdkconfig.defaults", "partitions/8mb.csv", "scripts/build.py"]) {
    assert.ok(isFirmwareInput(file), file);
  }
  assert.ok(isMetadataInput("images/xiao-web-console.png"));
  assert.ok(!isFirmwareInput("README.md") && !isMetadataInput("README.md"));
});

test("validateReleaseBuild checks size, sha256, chip and ELF hash", () => {
  const elfSha = "cd".repeat(32);
  const bytes = makeFakeAppBin({ elfShaHex: elfSha });
  assert.equal(parseAppImageHeader(bytes).projectName, "tanzhen");
  const descriptor = {
    project_id: randomUUID(),
    board_id: "seeed-studio/xiao-esp32-s3",
    soc: "esp32s3",
    version: "abcdef123456",
    sdk_version: "9.6.2",
    idf_version: "5.5.4",
    source_revision: "e".repeat(40),
    app: { file: "app.bin", size: bytes.length, sha256: sha256(bytes), elf_sha256: elfSha },
  };
  assert.equal(validateReleaseBuild(descriptor, bytes).board_id, "seeed-studio/xiao-esp32-s3");
  const wrongChip = makeFakeAppBin({ chipId: 13 });
  assert.throws(
    () => validateReleaseBuild({ ...descriptor, app: { file: "app.bin", size: wrongChip.length, sha256: sha256(wrongChip) } }, wrongChip),
    /chip_id/,
  );
  assert.equal(detectImageContentType(makeFakeWebp("x"), "cover.png"), null);
});

test("syncProjectMetadata points EspHub at the repo root and publishReleaseDir uploads the app", async () => {
  const work = await mkdtemp(join(tmpdir(), "tanzhen-publish-"));
  const projectId = randomUUID();
  const staged = new Map();
  const existing = makeFakeWebp("existing-cover");
  const fresh = makeFakeWebp("new-screenshot");
  let metadataPayload;

  const server = http.createServer(async (req, res) => {
    const chunks = [];
    for await (const chunk of req) chunks.push(chunk);
    const body = Buffer.concat(chunks);
    const url = new URL(req.url, "http://127.0.0.1");
    if (req.method === "PUT" && url.pathname.startsWith("/r2/")) {
      staged.set(url.pathname.slice(4), body);
      res.end();
      return;
    }
    assert.equal(req.headers.authorization, "Bearer ak_test");
    res.setHeader("Content-Type", "application/json");
    if (req.method === "POST" && url.pathname === "/v1/uploads") {
      const { files } = JSON.parse(body.toString("utf8"));
      const uploads = files.map(() => {
        const id = randomUUID();
        return { id, method: "PUT", url: `http://127.0.0.1:${server.address().port}/r2/${id}`, headers: {} };
      });
      res.statusCode = 201;
      res.end(JSON.stringify({ uploads }));
    } else if (req.method === "GET" && url.pathname === `/v1/projects/${projectId}`) {
      res.end(JSON.stringify({ id: projectId, images: [{ sha256: sha256(existing) }] }));
    } else if (req.method === "PUT" && url.pathname === `/v1/projects/${projectId}`) {
      metadataPayload = JSON.parse(body.toString("utf8"));
      res.end(JSON.stringify({ id: projectId, name: metadataPayload.name }));
    } else if (req.method === "POST" && url.pathname === `/v1/projects/${projectId}/releases`) {
      const parsed = JSON.parse(body.toString("utf8"));
      assert.equal(sha256(staged.get(parsed.app.upload_id)), parsed.app.sha256);
      res.statusCode = 201;
      res.end(JSON.stringify({ project_id: projectId, board_id: parsed.board_id, version: parsed.version, promoted: parsed.promote }));
    } else {
      res.statusCode = 404;
      res.end("{}");
    }
  });
  await new Promise((r) => server.listen(0, "127.0.0.1", r));
  const apiUrl = `http://127.0.0.1:${server.address().port}`;

  try {
    await writeFile(join(work, "cover.webp"), existing);
    await writeFile(join(work, "shot.webp"), fresh);
    const image = (file, bytes, is_cover) => ({
      file, path: join(work, file), is_cover, content_type: "image/webp", size: bytes.length, sha256: sha256(bytes),
    });
    const synced = await syncProjectMetadata({
      project: {
        slug: "tanzhen", id: projectId, name: "Tanzhen", description: "probe", repo_path: null,
        images: [image("cover.webp", existing, true), image("shot.webp", fresh, false)],
      },
      apiUrl,
      apiKey: "ak_test",
    });
    assert.equal(synced.name, "Tanzhen");
    assert.equal(metadataPayload.repo_url, defaultRepoUrl);
    assert.equal(metadataPayload.repo_url, "https://github.com/esphub-ai/tanzhen");
    assert.equal(metadataPayload.repo_path, null);
    assert.equal(metadataPayload.images[0].upload_id, undefined);
    assert.ok(staged.has(metadataPayload.images[1].upload_id));

    const bytes = makeFakeAppBin();
    const dir = join(work, "dist", "seeed-studio_xiao-esp32-s3");
    await mkdir(dir, { recursive: true });
    await writeFile(join(dir, "app.bin"), bytes);
    await writeFile(join(dir, "build.json"), JSON.stringify({
      project_id: projectId, board_id: "seeed-studio/xiao-esp32-s3", soc: "esp32s3", version: "abcdef123456",
      sdk_version: "9.6.2", idf_version: "5.5.4", source_revision: "f".repeat(40),
      app: { file: "app.bin", size: bytes.length, sha256: sha256(bytes), elf_sha256: "ab".repeat(32) },
    }));
    const { status, body } = await publishReleaseDir({ dir, apiUrl, apiKey: "ak_test", promote: true });
    assert.equal(status, 201);
    assert.equal(body.board_id, "seeed-studio/xiao-esp32-s3");
  } finally {
    server.close();
    await rm(work, { recursive: true, force: true });
  }
});
