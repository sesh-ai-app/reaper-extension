import { StrictMode } from 'react';
import { createRoot } from 'react-dom/client';

// The shared styles come first, so every component stylesheet App pulls in follows them in
// the bundle and refines them rather than being overridden by them.
import './styles/fonts';
import './styles/brand-tokens.css';
import './styles/base.css';
import App from './App';
import './i18n';

const rootElement = document.getElementById('root');

if (!rootElement) {
	throw new Error('The #root element is missing from index.html — the UI cannot mount.');
}

createRoot(rootElement).render(
	<StrictMode>
		<App />
	</StrictMode>,
);
