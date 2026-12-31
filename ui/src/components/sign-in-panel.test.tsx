/**
 * @vitest-environment jsdom
 *
 * Tests for the sign-in panel, driven through the bridge receive path: every state arrives
 * as a `view:sign_in_state` payload through `seshAiBridge.receive`, exactly as
 * `CefPanelBrowserHost` delivers it, and the button's request leaves through
 * `seshAiBridgeSend`. Feeding the component props directly would leave the handler
 * registration, the reducer case, and the hook's sender untested, and those are the parts
 * a new message is most likely to be missing.
 *
 * **Validates: Requirements 15.2, 15.3, 30.3, 30.6**
 */
import {
	act, cleanup, fireEvent, render, screen,
} from '@testing-library/react';
import {
	afterEach, describe, expect, it,
} from 'vitest';
import {
	connectionStateBridgeMessageName,
	panelSignInBridgeMessageName,
	signInStateBridgeMessageName,
} from '../bridge/contract';
import type { ConnectionStateView, SignInStateView } from '../bridge/payloads';
import type { BridgeGlobal } from '../bridge/transport';
import { changeLocale } from '../i18n';
import { useConversationState, type ConversationStateApi } from '../state/use-conversation-state';
import { SignInPanel } from './sign-in-panel';

afterEach(async () => {
	cleanup();
	await changeLocale('en');
});

interface SentBridgeMessage {
	messageName: string;
	serializedJson: string;
}

interface Harness {
	sent: SentBridgeMessage[];
	publish: (messageName: string, payload: unknown) => void;
	api: () => ConversationStateApi;
}

/** The hook and the panel, wired as `App` wires them, over a fake pair of bridge globals. */
function renderSignInPanel({ bridgeAcceptsSends = true } = {}): Harness {
	const sent: SentBridgeMessage[] = [];
	const target: BridgeGlobal = bridgeAcceptsSends
		? {
			seshAiBridgeSend: (messageName: string, serializedJson: string) => {
				sent.push({ messageName, serializedJson });
			},
		}
		: {};
	let latest: ConversationStateApi | undefined;

	function Probe() {
		latest = useConversationState({ target, logger: { warn: () => {}, error: () => {} } });
		return <SignInPanel signIn={latest.state.signIn} requestSignIn={latest.requestSignIn} />;
	}

	render(<Probe />);

	return {
		sent,
		publish: (messageName: string, payload: unknown) => {
			act(() => {
				target.seshAiBridge?.receive(messageName, JSON.stringify(payload));
			});
		},
		api: () => {
			if (latest === undefined) {
				throw new Error('the probe component did not render');
			}
			return latest;
		},
	};
}

function publishSignInState(harness: Harness, view: SignInStateView): void {
	harness.publish(signInStateBridgeMessageName, view);
}

function signInButton(): HTMLButtonElement | null {
	return screen.queryByRole('button', { name: 'Sign in' });
}

function panelText(): string {
	return screen.getByRole('region').textContent ?? '';
}

describe('the sign-in panel', () => {
	it('shows nothing before the first sign-in state arrives', () => {
		// The extension may turn out to be `notConfigured`, so a button here would be a guess.
		const harness = renderSignInPanel();

		expect(harness.api().state.signIn).toBeNull();
		expect(screen.queryByRole('region')).toBeNull();
		expect(signInButton()).toBeNull();
	});

	it('offers the button when signed out', () => {
		const harness = renderSignInPanel();

		publishSignInState(harness, { state: 'signedOut', settingProblems: [] });

		expect(panelText()).toContain('You are not signed in.');
		expect(signInButton()).not.toBeNull();
	});

	it('offers the button when sign-in failed, with the reason marked as English', () => {
		const harness = renderSignInPanel();

		publishSignInState(harness, {
			state: 'failed',
			failureReason: 'The sign-in page was closed before sign-in finished.',
			settingProblems: [],
		});

		expect(panelText()).toContain('Sign-in did not complete.');
		const reason = screen.getByText('The sign-in page was closed before sign-in finished.');
		expect(reason.getAttribute('lang')).toBe('en');
		expect(signInButton()).not.toBeNull();
	});

	it.each(['awaitingSignIn', 'exchangingCode'] as const)('shows sign-in in progress and no button in %s', (state) => {
		const harness = renderSignInPanel();

		publishSignInState(harness, { state, settingProblems: [] });

		expect(panelText()).toContain('Signing in.');
		expect(signInButton()).toBeNull();
	});

	it.each(['signedIn', 'refreshing'] as const)('shows signed in and no button in %s', (state) => {
		const harness = renderSignInPanel();

		publishSignInState(harness, { state, settingProblems: [] });

		expect(panelText()).toContain('Signed in.');
		expect(signInButton()).toBeNull();
	});

	it('shows "not configured" in place of the button, one entry per problem', () => {
		const harness = renderSignInPanel();

		publishSignInState(harness, {
			state: 'notConfigured',
			settingProblems: [
				{ kind: 'missing', setting: 'SESH_AI_SERVER_HOST' },
				{ kind: 'invalid', setting: 'SESH_AI_COGNITO_TOKEN_ENDPOINT' },
				{ kind: 'malformedSettingsFile' },
			],
		});

		expect(screen.getByRole('heading', { name: 'Sesh AI is not configured' })).toBeTruthy();
		expect(signInButton()).toBeNull();
		expect(screen.queryByRole('button')).toBeNull();

		const entries = screen.getAllByRole('listitem').map((entry) => entry.textContent);
		expect(entries).toEqual([
			'SESH_AI_SERVER_HOST is missing.',
			'SESH_AI_COGNITO_TOKEN_ENDPOINT is invalid.',
			'The settings file is malformed, so none of its values were used.',
		]);
	});

	it('translates the sentence around a setting name and leaves the name as it is', async () => {
		await changeLocale('de');
		const harness = renderSignInPanel();

		publishSignInState(harness, {
			state: 'notConfigured',
			settingProblems: [{ kind: 'missing', setting: 'SESH_AI_COGNITO_CLIENT_ID' }],
		});

		expect(screen.getByRole('heading', { name: 'Sesh AI ist nicht konfiguriert' })).toBeTruthy();
		expect(screen.getByRole('listitem').textContent).toBe('SESH_AI_COGNITO_CLIENT_ID fehlt.');
		expect(screen.getByText('SESH_AI_COGNITO_CLIENT_ID').tagName).toBe('CODE');
	});

	it('sends exactly one panel:sign_in with {} per press, and waits for the next state', () => {
		const harness = renderSignInPanel();
		publishSignInState(harness, { state: 'signedOut', settingProblems: [] });

		fireEvent.click(signInButton() as HTMLButtonElement);

		expect(harness.sent).toEqual([{ messageName: panelSignInBridgeMessageName, serializedJson: '{}' }]);
		expect(signInButton()?.disabled).toBe(true);

		// A second press before the extension answers sends nothing more.
		fireEvent.click(signInButton() as HTMLButtonElement);
		expect(harness.sent).toHaveLength(1);

		// The extension's answer replaces the view; a later failure offers the button again.
		publishSignInState(harness, {
			state: 'failed',
			failureReason: 'Sign-in was cancelled.',
			settingProblems: [],
		});
		expect(signInButton()?.disabled).toBe(false);
	});

	it('says so when the bridge would not take the request', () => {
		const harness = renderSignInPanel({ bridgeAcceptsSends: false });
		publishSignInState(harness, { state: 'signedOut', settingProblems: [] });

		fireEvent.click(signInButton() as HTMLButtonElement);

		expect(screen.getByRole('alert').textContent).toContain('sign-in did not start');
		expect(signInButton()?.disabled).toBe(false);
	});

	it('keeps sign-in state apart from connection state', () => {
		// A producer can be signed in and disconnected. Neither publish touches the other field.
		const harness = renderSignInPanel();
		const disconnected: ConnectionStateView = {
			state: 'disconnected',
			consecutiveFailedAttempts: 3,
			reconnectionDelayMilliseconds: 0,
			requiredProducerAction: 'none',
			notice: 'Not connected.',
		};

		publishSignInState(harness, { state: 'signedIn', settingProblems: [] });
		harness.publish(connectionStateBridgeMessageName, disconnected);

		expect(harness.api().state.signIn).toEqual({ state: 'signedIn', settingProblems: [] });
		expect(harness.api().state.connection).toEqual(disconnected);
		expect(panelText()).toContain('Signed in.');
	});
});
