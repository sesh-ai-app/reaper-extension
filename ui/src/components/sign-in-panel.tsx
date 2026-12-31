/**
 * Whether the producer is signed in, the button that starts a sign-in, and the "not
 * configured" list (requirements 15.2, 15.3, 30.3, 30.6).
 *
 * ---------------------------------------------------------------------------
 * The button appears only where pressing it can do something
 *
 * The extension starts a sign-in for `panel:sign_in` only in `signedOut` and `failed`, and
 * discards it in every other state (requirement 30.7). So the button is drawn for those two
 * states and no others: a button that is silently ignored is worse than no button. The
 * gate is still the extension's. This side only declines to offer what it would refuse.
 *
 * After a press the button goes quiet until the next `view:sign_in_state` arrives, which is
 * how the extension says what it did with the request. Each publish is a freshly parsed
 * object, so "the view the press was made against" is an identity comparison and needs no
 * effect to reset it.
 *
 * ---------------------------------------------------------------------------
 * The failure reason is English, and is marked as such
 *
 * `failureReason` comes from the Token Manager's fixed table in C++ and is the payload's one
 * free-text field. It is shown below a translated line saying that sign-in did not
 * complete, and marked `lang="en"` so a screen reader reading a German panel switches voice
 * for it, as the connection status does for the server's notice.
 *
 * ---------------------------------------------------------------------------
 * Setting problems are sentences built here
 *
 * The problem entries carry no text, only a `kind` and a setting name, so the sentence is a
 * translation and the setting name is interpolated into it unchanged. It is the name the
 * producer types into an environment variable or the settings file, so translating it
 * would make it wrong.
 */
import { useState } from 'react';
import { Trans, useTranslation } from 'react-i18next';
import type { SettingProblem, SignInState, SignInStateView } from '../bridge/payloads';
import type { BridgeSendOutcome } from '../bridge/send';
import './sign-in-panel.css';

/** The status line for each state that has one. `notConfigured` has a heading and a list instead. */
const translationKeyForState: Readonly<Record<Exclude<SignInState, 'notConfigured'>, string>> = {
	signedOut: 'signIn.signedOut',
	failed: 'signIn.failed',
	awaitingSignIn: 'signIn.inProgress',
	exchangingCode: 'signIn.inProgress',
	signedIn: 'signIn.signedIn',
	refreshing: 'signIn.signedIn',
};

/** Requirement 30.6: the two states in which the extension acts on `panel:sign_in`. */
function offersSignInButton(state: SignInState): boolean {
	return state === 'signedOut' || state === 'failed';
}

/** A stable key for a problem. The extension reports at most one per setting, plus one for the file. */
function settingProblemKey(problem: SettingProblem): string {
	return problem.kind === 'malformedSettingsFile' ? problem.kind : `${problem.kind}:${problem.setting}`;
}

function SettingProblemSentence({ problem }: { problem: SettingProblem }) {
	const { t } = useTranslation();

	if (problem.kind === 'malformedSettingsFile') {
		return <>{t('signIn.notConfigured.malformedSettingsFile')}</>;
	}

	return (
		<Trans
			i18nKey={`signIn.notConfigured.${problem.kind}`}
			values={{ setting: problem.setting }}
			components={{ settingName: <code className="sign-in-panel__setting-name" translate="no" /> }}
		/>
	);
}

/** The last press of the button, and the view that was on screen when it was made. */
interface SignInButtonPress {
	view: SignInStateView;

	/** Whether the bridge took the `panel:sign_in`. Not whether a sign-in started. */
	sent: boolean;
}

export interface SignInPanelProps {
	/**
	 * `state.signIn` — the last `view:sign_in_state` published, or `null` before the first.
	 * Null renders nothing: the extension may turn out to be `notConfigured`, and a sign-in
	 * button offered during startup to a producer who cannot sign in would be a guess.
	 */
	signIn: SignInStateView | null;

	/** Sends one `panel:sign_in`. */
	requestSignIn: () => BridgeSendOutcome;
}

export function SignInPanel({ signIn, requestSignIn }: SignInPanelProps) {
	const { t } = useTranslation();
	const [lastPress, setLastPress] = useState<SignInButtonPress | null>(null);

	if (signIn === null) {
		return null;
	}

	if (signIn.state === 'notConfigured') {
		return (
			<section
				className="sign-in-panel sign-in-panel--notConfigured"
				aria-labelledby="sign-in-panel-not-configured-heading"
			>
				<h2 id="sign-in-panel-not-configured-heading" className="sign-in-panel__heading">
					{t('signIn.notConfigured.heading')}
				</h2>
				<p className="sign-in-panel__explanation">{t('signIn.notConfigured.explanation')}</p>
				<ul className="sign-in-panel__problems">
					{signIn.settingProblems.map((problem) => (
						<li key={settingProblemKey(problem)} className="sign-in-panel__problem">
							<SettingProblemSentence problem={problem} />
						</li>
					))}
				</ul>
			</section>
		);
	}

	// Both describe the press made against the view on screen, and lapse when a new one arrives.
	const pressIsCurrent = lastPress !== null && lastPress.view === signIn;
	const awaitingAnswerToPress = pressIsCurrent && lastPress.sent;
	const showsSendRefusal = pressIsCurrent && !lastPress.sent;

	const pressSignIn = () => {
		const outcome = requestSignIn();

		setLastPress({ view: signIn, sent: outcome.disposition === 'sent' });
	};

	return (
		<section
			className={`sign-in-panel sign-in-panel--${signIn.state}`}
			aria-label={t('signIn.regionLabel')}
			data-sign-in-state={signIn.state}
		>
			<p className="sign-in-panel__status" aria-live="polite">
				{t(translationKeyForState[signIn.state])}
			</p>
			{signIn.state === 'failed' && (
				<p className="sign-in-panel__failure-reason">
					{t('signIn.failureReasonLabel')}
					{' '}
					<span lang="en">{signIn.failureReason}</span>
				</p>
			)}
			{offersSignInButton(signIn.state) && (
				<button
					type="button"
					className="sign-in-panel__button button-primary"
					onClick={pressSignIn}
					disabled={awaitingAnswerToPress}
				>
					{t('signIn.signInButton')}
				</button>
			)}
			{showsSendRefusal && (
				<p className="sign-in-panel__send-refused" role="alert">{t('signIn.sendRefused')}</p>
			)}
		</section>
	);
}
