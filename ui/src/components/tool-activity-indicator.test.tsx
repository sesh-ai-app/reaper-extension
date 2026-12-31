/**
 * @vitest-environment jsdom
 *
 * Tests for the activity indicator and the phase it derives.
 *
 * **Validates: Requirements 15.2**
 */

import { cleanup, render, screen } from '@testing-library/react';
import {
	afterEach, describe, expect, it,
} from 'vitest';

import type { AgentResponseView, StreamErrorView } from '../bridge/payloads';
import '../i18n';
import {
	conversationReducer,
	initialConversationState,
	type ConversationAction,
	type ConversationMessage,
} from '../state/conversation-reducer';
import {
	ToolActivityIndicator,
	toolActivityPhaseFor,
	type ToolActivityInput,
} from './tool-activity-indicator';

afterEach(cleanup);

const producerPrompt: ConversationMessage = {
	kind: 'producer',
	id: 'producer:1',
	promptText: 'Add a drum bus',
	sentAt: 1_700_000_000_000,
};

const finishedResponse: ConversationMessage = {
	kind: 'assistant',
	id: 'message-1',
	conversationId: '01JQCONVERSATION',
	turnId: 'turn-1',
	text: 'Added it.',
	textMayBeIncomplete: false,
	missingSequences: [],
	appliedDeltaCount: 2,
	reconciledWithAssembledText: true,
};

const streamingView: AgentResponseView = {
	active: true,
	conversationId: '01JQCONVERSATION',
	turnId: 'turn-1',
	messageId: 'message-1',
	state: 'streaming',
	text: 'Adding',
	openedImplicitly: false,
	appliedDeltaCount: 1,
	missingSequences: [],
	textMayBeIncomplete: false,
	reconciledWithAssembledText: false,
};

const streamError: StreamErrorView = {
	code: 'tool_execution_failed',
	message: 'The track could not be created.',
	envelopeType: 'request:tool',
	validationErrors: '',
};

function activityInput(overrides: Partial<ToolActivityInput> = {}): ToolActivityInput {
	return {
		messages: initialConversationState.messages,
		streamingResponse: initialConversationState.streamingResponse,
		streamError: initialConversationState.streamError,
		...overrides,
	};
}

describe('the activity phase', () => {
	it('is idle before anything has been asked', () => {
		expect(toolActivityPhaseFor(activityInput())).toBe('idle');
	});

	it('waits once a prompt is out and nothing has come back', () => {
		expect(toolActivityPhaseFor(activityInput({ messages: [producerPrompt] }))).toBe('awaitingResponse');
	});

	it('reports streaming once text is arriving', () => {
		expect(
			toolActivityPhaseFor(activityInput({
				messages: [producerPrompt],
				streamingResponse: streamingView,
			})),
		).toBe('streamingResponse');
	});

	it('returns to idle once the response has landed in the transcript', () => {
		expect(
			toolActivityPhaseFor(activityInput({ messages: [producerPrompt, finishedResponse] })),
		).toBe('idle');
	});

	it('stops waiting when the turn failed', () => {
		// The error is shown elsewhere. A spinner left under it would say the opposite of it.
		expect(
			toolActivityPhaseFor(activityInput({ messages: [producerPrompt], streamError })),
		).toBe('idle');
	});
});

describe('the activity phase through a turn that paused for a confirmation', () => {
	// The bridge messages the panel receives, in order, as the reducer folds them. The views
	// are what the C++ Stream Presenter publishes: the first leg stopped on `tool_use`, then
	// the continuation on the same turn under a new message identifier.
	const pausedFirstLeg: AgentResponseView = {
		...streamingView, state: 'ended', text: '', appliedDeltaCount: 0, stopReason: 'tool_use',
	};
	const continuation: AgentResponseView = {
		...streamingView, messageId: 'message-2', text: '', appliedDeltaCount: 0,
	};
	const agentError: StreamErrorView = {
		code: 'stream_failed',
		message: 'Sesh AI could not finish that request.',
		envelopeType: 'error:agent',
		validationErrors: '',
	};

	const throughTheConfirmation: ConversationAction[] = [
		{
			kind: 'producerPromptSent', id: 'producer:1', promptText: 'add 3 mono audio tracks', sentAt: 1,
		},
		{ kind: 'agentResponsePublished', view: { ...streamingView, text: '' } },
		{ kind: 'agentResponsePublished', view: pausedFirstLeg },
		{
			kind: 'confirmationPending',
			view: {
				requestId: 'confirm-1',
				actionSummary: 'Add three tracks',
				details: 'Three mono audio tracks',
				riskLevel: 'low',
				riskLevelReported: true,
				confirmationWindowSeconds: 120,
				descriptionComplete: true,
			},
		},
		{ kind: 'confirmationAnswerSubmitted', requestId: 'confirm-1' },
		{
			kind: 'confirmationResolved',
			view: {
				requestId: 'confirm-1',
				resolution: 'approved',
				answeringClient: 'extension',
				answeredByThisClient: true,
				localVerdict: 'approved',
				contradictsLocalVerdict: false,
				nothingWasChanged: false,
			},
		},
	];

	function phaseAfter(actions: readonly ConversationAction[]) {
		const state = actions.reduce(conversationReducer, initialConversationState);

		return { state, phase: toolActivityPhaseFor(state) };
	}

	it('streams the resumed response and goes idle on its stop', () => {
		const streaming = phaseAfter([
			...throughTheConfirmation,
			{ kind: 'agentResponsePublished', view: continuation },
			{ kind: 'agentResponsePublished', view: { ...continuation, text: 'Added', appliedDeltaCount: 1 } },
		]);

		expect(streaming.phase).toBe('streamingResponse');
		expect(streaming.state.streamingResponse?.messageId).toBe('message-2');

		const stopped = phaseAfter([
			...throughTheConfirmation,
			{ kind: 'agentResponsePublished', view: continuation },
			{
				kind: 'agentResponsePublished',
				view: {
					...continuation, state: 'ended', text: 'Added three tracks.', appliedDeltaCount: 1, stopReason: 'end_turn',
				},
			},
		]);

		expect(stopped.phase).toBe('idle');
		expect(stopped.state.messages.at(-1)).toMatchObject({ id: 'message-2', text: 'Added three tracks.' });
	});

	it('shows the error and goes idle when error:agent ends the resumed response', () => {
		// The presenter ends the open response for the error's turn and publishes it beside
		// the error, in the same tick.
		const { state, phase } = phaseAfter([
			...throughTheConfirmation,
			{ kind: 'agentResponsePublished', view: continuation },
			{ kind: 'agentResponsePublished', view: { ...continuation, state: 'ended' } },
			{ kind: 'streamErrorPublished', view: agentError },
		]);

		expect(phase).toBe('idle');
		expect(state.streamError).toStrictEqual(agentError);
		expect(state.streamingResponse).toBeNull();
	});

	it('shows the error and goes idle when error:agent arrives before the resumed response started', () => {
		const { state, phase } = phaseAfter([
			...throughTheConfirmation,
			{ kind: 'streamErrorPublished', view: agentError },
		]);

		expect(phase).toBe('idle');
		expect(state.streamError?.envelopeType).toBe('error:agent');
	});
});

describe('the activity indicator', () => {
	it('shows nothing while idle', () => {
		const { container } = render(<ToolActivityIndicator phase="idle" />);

		expect(container.textContent).toBe('');
	});

	it('announces that the request is being worked on', () => {
		render(<ToolActivityIndicator phase="awaitingResponse" />);

		expect(screen.getByRole('status').textContent).toContain('working on your request');
	});

	it('announces that a response is arriving', () => {
		render(<ToolActivityIndicator phase="streamingResponse" />);

		expect(screen.getByRole('status').textContent).toContain('responding');
	});
});
