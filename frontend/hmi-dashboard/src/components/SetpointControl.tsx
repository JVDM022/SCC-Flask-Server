import { useEffect, useState } from 'react';
import type { FormEvent } from 'react';
import { useMutation, useQueryClient } from '@tanstack/react-query';
import { Minus, Plus, Thermometer } from 'lucide-react';

import { queueSetpoint } from '../api/client';
import type { SetpointStatus } from '../types/domain';
import { formatNumber } from '../utils';

const STEP_C = 0.5;
// Pump stop point sits this far below the target (firmware PUMP_HYSTERESIS).
const PUMP_HYSTERESIS_C = 2;

interface SetpointControlProps {
  setpoint: SetpointStatus | undefined;
  controllerSetpointC: number | null | undefined;
  heaterOn: boolean;
}

export function SetpointControl({ setpoint, controllerSetpointC, heaterOn }: SetpointControlProps) {
  const queryClient = useQueryClient();
  const minC = setpoint?.min_c ?? 120;
  const maxC = setpoint?.max_c ?? 128.5;
  const targetC = setpoint?.setpoint_c ?? null;
  const [draft, setDraft] = useState('');
  const [dirty, setDirty] = useState(false);

  // Follow the saved target until the operator starts editing.
  useEffect(() => {
    if (!dirty && targetC !== null) setDraft(targetC.toFixed(1));
  }, [targetC, dirty]);

  const mutation = useMutation({
    mutationFn: queueSetpoint,
    onSuccess: (result) => {
      queryClient.setQueryData(['control-setpoint'], result);
      queryClient.invalidateQueries({ queryKey: ['control-setpoint'] });
      queryClient.invalidateQueries({ queryKey: ['control-commands'] });
      queryClient.invalidateQueries({ queryKey: ['dashboard-data'] });
      setDirty(false);
    },
  });

  const value = Number(draft);
  const valid = draft.trim() !== '' && Number.isFinite(value) && value >= minC && value <= maxC;
  const unchanged = valid && targetC !== null && Math.abs(value - targetC) < 0.005;
  const delivering = Boolean(setpoint?.requested && !setpoint.applied);

  const nudge = (delta: number) => {
    const base = Number.isFinite(value) && draft.trim() !== '' ? value : targetC ?? setpoint?.default_c ?? 125;
    const next = Math.min(maxC, Math.max(minC, Math.round((base + delta) / STEP_C) * STEP_C));
    setDraft(next.toFixed(1));
    setDirty(true);
  };

  const submit = (event: FormEvent) => {
    event.preventDefault();
    if (valid && !unchanged) mutation.mutate(Math.round(value * 100) / 100);
  };

  const badge = mutation.isPending ? 'Sending…' : delivering ? 'Waiting for controller' : `${formatNumber(targetC, 1)} C`;
  const tone = mutation.isPending || delivering ? 'pending' : 'on';
  const pumpStartC = targetC;
  const pumpStopC = targetC === null ? null : Math.max(minC, targetC - PUMP_HYSTERESIS_C);
  const ramping = heaterOn && controllerSetpointC != null && targetC !== null && Math.abs(controllerSetpointC - targetC) >= 0.05;

  return (
    <div className="actuator-card actuator-card--setpoint">
      <div className="actuator-card__head">
        <Thermometer size={18} />
        <span className="actuator-card__name">Target Temperature</span>
        <span className={`actuator-state actuator-state--${tone}`}>{badge}</span>
      </div>
      <p className="actuator-card__detail">
        {ramping
          ? `Controller ramping: now ${formatNumber(controllerSetpointC, 1)} C`
          : `Pump doses at ${formatNumber(pumpStartC, 1)} C, stops at ${formatNumber(pumpStopC, 1)} C`}
      </p>
      <form className="setpoint-form" onSubmit={submit}>
        <button className="setpoint-step" type="button" onClick={() => nudge(-STEP_C)} aria-label="Lower target by 0.5 C">
          <Minus size={16} />
        </button>
        <label className="setpoint-input">
          <input
            type="number"
            inputMode="decimal"
            min={minC}
            max={maxC}
            step={STEP_C}
            value={draft}
            onChange={(event) => {
              setDraft(event.target.value);
              setDirty(true);
            }}
            aria-label="Target temperature in C"
          />
          <span>C</span>
        </label>
        <button className="setpoint-step" type="button" onClick={() => nudge(STEP_C)} aria-label="Raise target by 0.5 C">
          <Plus size={16} />
        </button>
        <button
          className="safety-button safety-button--setpoint"
          type="submit"
          disabled={!valid || unchanged || mutation.isPending}
        >
          {mutation.isPending ? 'Sending…' : 'Set'}
        </button>
      </form>
      <p className={`setpoint-hint ${!valid && draft.trim() !== '' ? 'setpoint-hint--error' : ''}`}>
        {mutation.error instanceof Error
          ? mutation.error.message
          : !valid && draft.trim() !== ''
            ? `Enter a value from ${minC} to ${maxC} C`
            : `Allowed range ${minC} to ${maxC} C`}
      </p>
    </div>
  );
}
