/**
 * @vitest-environment node
 *
 * The built panel loads its fonts and its logo from the bundle and from nowhere else
 * (branding/Sesh-AI-Branding-v0.2.md, section 7; requirement 15.1).
 *
 * Runs the production build into a temporary directory, with the project's own
 * `vite.config.ts`, and reads what it wrote: every `@font-face` points at a woff2 file the
 * build emitted, resolved against the script's own URL so it works from `file://`; no
 * stylesheet reaches the network; the only absolute URLs anywhere in the script are a short
 * list of strings that are never fetched (XML namespaces and the documentation links in
 * library error messages); the waveform symbol is inlined from the copy in `src/assets`;
 * and the fonts' licence texts are in the notices the install ships.
 *
 * **Validates: Requirements 15.1**
 */
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { build } from 'vite';
import {
	afterAll, beforeAll, describe, expect, it,
} from 'vitest';

const userInterfaceRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');

/**
 * Absolute URLs the bundle may contain, as prefixes. None is loaded: the first five are
 * namespace identifiers React DOM and the markdown renderer compare element namespaces
 * against, and the rest are links printed in library error messages.
 */
const permittedAbsoluteUrlPrefixes = [
	'http://www.w3.org/1999/xlink',
	'http://www.w3.org/2000/svg',
	'http://www.w3.org/XML/1998/namespace',
	'http://www.w3.org/1998/Math/MathML',
	'http://www.w3.org/1999/xhtml',
	'https://react.dev/errors/',
	'https://react.i18next.com/',
	'https://github.com/syntax-tree/',
];

const absoluteUrlPattern = /https?:\/\/[^\s"'`)\\<>]+/g;
const fontFacePattern = /@font-face\{([^}]*)\}/g;

// How Vite writes an asset URL into CSS that the IIFE injects: resolved against the URL of
// the script being run, which is `<page>/assets/index-*.js`, so it needs no origin.
const scriptRelativeFontUrlPattern = /url\(`\+new URL\(`([^`]+\.woff2)`,document\.currentScript/g;

let outputDirectory = '';
let script = '';
let html = '';
let notices = '';
let emittedAssetNames: string[] = [];

beforeAll(async () => {
	outputDirectory = fs.mkdtempSync(path.join(os.tmpdir(), 'sesh-ai-ui-build-'));

	// Vitest runs with NODE_ENV=test, which Vite would read as "not production" and bundle
	// React's development build. The build under test is the one `npm run build` makes.
	const previousNodeEnvironment = process.env.NODE_ENV;
	process.env.NODE_ENV = 'production';

	try {
		await build({
			root: userInterfaceRoot,
			configFile: path.join(userInterfaceRoot, 'vite.config.ts'),
			mode: 'production',
			logLevel: 'silent',
			build: { outDir: outputDirectory, emptyOutDir: true, sourcemap: false },
		});
	} finally {
		process.env.NODE_ENV = previousNodeEnvironment;
	}

	emittedAssetNames = fs.readdirSync(path.join(outputDirectory, 'assets'));
	const scriptName = emittedAssetNames.find((name) => name.endsWith('.js'));

	script = fs.readFileSync(path.join(outputDirectory, 'assets', scriptName ?? ''), 'utf8');
	html = fs.readFileSync(path.join(outputDirectory, 'index.html'), 'utf8');
	notices = fs.readFileSync(path.join(outputDirectory, 'third-party-licenses.md'), 'utf8');
}, 120_000);

afterAll(() => {
	if (outputDirectory.length > 0) {
		fs.rmSync(outputDirectory, { recursive: true, force: true });
	}
});

describe('the built panel', () => {
	it('declares Inter and IBM Plex Mono only from woff2 files the build emitted beside the script', () => {
		const fontFaces = [...script.matchAll(fontFacePattern)].map((match) => match[1] ?? '');
		const families = new Set(fontFaces.map((fontFace) => /font-family:([^;]+)/.exec(fontFace)?.[1]?.replaceAll(/["']/g, '')));

		expect(families).toEqual(new Set(['Inter', 'IBM Plex Mono']));

		fontFaces.forEach((fontFace) => {
			const fontUrls = [...fontFace.matchAll(scriptRelativeFontUrlPattern)].map((match) => match[1]);

			expect(fontUrls).toHaveLength(1);
			expect(emittedAssetNames).toContain(fontUrls[0]);
		});

		// Inter 400, 500, 600 and Plex Mono 400, 500, each in latin and latin-ext.
		expect(fontFaces).toHaveLength(10);
		expect(emittedAssetNames.filter((name) => name.endsWith('.woff2'))).toHaveLength(10);
	});

	it('has no stylesheet that reaches the network', () => {
		expect(script).not.toMatch(/url\(\s*["'`]?(https?:)?\/\//i);
		expect(script).not.toMatch(/@import/);
		expect(html).not.toMatch(/https?:\/\//);
		expect(html).not.toMatch(/<link\b/);
	});

	it('contains no absolute URL but namespaces and the documentation links in error messages', () => {
		const unexpectedUrls = [...script.matchAll(absoluteUrlPattern)]
			.map((match) => match[0])
			.filter((url) => !permittedAbsoluteUrlPrefixes.some((prefix) => url.startsWith(prefix)));

		expect([...new Set(unexpectedUrls)]).toEqual([]);
	});

	it('inlines the waveform symbol from its copy in src/assets', () => {
		const symbol = fs.readFileSync(path.join(userInterfaceRoot, 'src', 'assets', 'sesh-ai-waveform.svg'), 'utf8');
		const inlined = /data:image\/svg\+xml,[^"`]+/.exec(script)?.[0];

		expect(inlined).toBeDefined();

		const decoded = decodeURIComponent(inlined ?? '');
		const pathData = [...symbol.matchAll(/d="([^"]+)"/g)].map((match) => match[1] ?? '');

		expect(pathData).toHaveLength(6);
		pathData.forEach((data) => {
			expect(decoded).toContain(data);
		});
		expect(decoded).toContain('#977FA0');
	});

	it('paints the page --sesh-bg in <head>, before the script loads, so it never shows white first', () => {
		const tokens = fs.readFileSync(path.join(userInterfaceRoot, 'src', 'styles', 'brand-tokens.css'), 'utf8');
		const backgroundToken = /--sesh-bg:\s*(#[0-9a-f]{6})\s*;/i.exec(tokens)?.[1];
		expect(backgroundToken).toBeDefined();
		const head = /<head>([\s\S]*)<\/head>/.exec(html)?.[1] ?? '';
		const inlineStyle = /<style>([\s\S]*?)<\/style>/.exec(head)?.[1] ?? '';
		const inlineBackground = /background:\s*(#[0-9a-f]{6})\b/i.exec(inlineStyle)?.[1];
		expect(inlineBackground?.toLowerCase()).toBe(backgroundToken?.toLowerCase());
		expect(head.indexOf('<style>')).toBeLessThan(head.indexOf('<script'));
	});

	it('carries both fonts\' SIL Open Font Licence in the notices it writes', () => {
		expect(notices).toContain('## @fontsource/inter - ');
		expect(notices).toContain('## @fontsource/ibm-plex-mono - ');
		expect(notices.match(/SIL OPEN FONT LICENSE Version 1\.1/g)?.length).toBeGreaterThanOrEqual(2);
	});
});
