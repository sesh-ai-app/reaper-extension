/**
 * The two brand fonts, bundled (branding/Sesh-AI-Branding-v0.2.md, sections 4 and 7).
 *
 * Each import is one of Fontsource's `@font-face` sheets for a single subset and weight, so
 * Vite emits exactly these woff2 files into `dist/assets/` and nothing reaches the network.
 * The packages are pinned in package.json, and their SIL Open Font Licence texts reach
 * `third-party-licenses.md` the same way every other bundled package's licence does: Vite's
 * `build.license` output lists the package these stylesheets belong to.
 *
 * Weights: Inter at 400 for body text, 500 and 600 for labels, headings and buttons; IBM
 * Plex Mono at 400 for the prompt entry and readouts, and 500 for the wordmark. Nothing in
 * the panel is italic: markdown emphasis falls back to a synthesised oblique, which is
 * cheaper than four more files for the odd emphasised word.
 *
 * Subsets: `latin` and `latin-ext`. Latin covers English, German, Spanish, French, Italian
 * and Brazilian Portuguese, six of the seven panel languages. Latin Extended covers the
 * Central European and other accented letters that turn up in what the panel cannot
 * choose, such as track names, file names and the producer's own prompts. Each sheet
 * carries a `unicode-range`, so the latin-ext file is read only when such a letter is on
 * screen. Neither font has Japanese glyphs; Japanese falls through the font stacks in
 * `brand-tokens.css` to the platform's own fonts, as it would for any Latin-only face.
 */
import '@fontsource/inter/latin-400.css';
import '@fontsource/inter/latin-ext-400.css';
import '@fontsource/inter/latin-500.css';
import '@fontsource/inter/latin-ext-500.css';
import '@fontsource/inter/latin-600.css';
import '@fontsource/inter/latin-ext-600.css';
import '@fontsource/ibm-plex-mono/latin-400.css';
import '@fontsource/ibm-plex-mono/latin-ext-400.css';
import '@fontsource/ibm-plex-mono/latin-500.css';
import '@fontsource/ibm-plex-mono/latin-ext-500.css';
