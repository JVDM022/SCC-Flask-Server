import { useEffect, useState } from 'react';
import { useMutation, useQuery, useQueryClient } from '@tanstack/react-query';
import { Flame, Power, PowerOff, RotateCcw, ShieldAlert, ShieldCheck } from 'lucide-react';
import type { LucideIcon } from 'lucide-react';

import {
  fetchControlCommands,
  fetchSetpoint,
  queueHeaterCommand,
  queueManualKill,
  queuePowerCommand,
  queuePumpCommand,
} from '../api/client';
import type { Telemetry } from '../types/domain';
import { formatNumber, modeLabel } from '../utils';
import { SetpointControl } from './SetpointControl';

type Actuator = 'heater' | 'pump';
type ControlAction = 'heater' | 'pump' | 'power' | 'kill';

interface ControlRequest {
  action: ControlAction;
  enabled: boolean;
}

interface PendingTarget {
  target: boolean;
  since: number;
}

type PendingState = Record<Actuator, PendingTarget | null>;

// How long to wait for telemetry to reflect a command before flagging it.
const CONFIRM_TIMEOUT_MS = 20_000;
// After this the panel stops showing "Turning on/off" and reverts to telemetry.
const PENDING_EXPIRY_MS = 60_000;
// A queued command older than this means the NUC gateway is not polling.
const DELIVERY_WARNING_S = 6;
// Arduino telemetry arrives every ~1 s; older than this is treated as stale.
const TELEMETRY_STALE_S = 15;

const sendControl = ({ action, enabled }: ControlRequest): Promise<{ status: string; id: number }> => {
  switch (action) {
    case 'heater':
      return queueHeaterCommand(enabled);
    case 'pump':
      return queuePumpCommand(enabled);
    case 'power':
      return queuePowerCommand(enabled);
    case 'kill':
      return queueManualKill(enabled);
  }
};

function secondsBetween(later?: string | null, earlier?: string | null): number | null {
  if (!later || !earlier) return null;
  const a = Date.parse(later);
  const b = Date.parse(earlier);
  if (Number.isNaN(a) || Number.isNaN(b)) return null;
  return Math.max(0, (a - b) / 1000);
}

interface ManualControlPanelProps {
  latest: Telemetry | null;
}

export function ManualControlPanel({ latest }: ManualControlPanelProps) {
  const queryClient = useQueryClient();
  const [pending, setPending] = useState<PendingState>({ heater: null, pump: null });
  const [now, setNow] = useState(() => Date.now());

  const heaterOn = Boolean(latest?.mode);
  const pumpOn = Boolean(latest?.pump_enabled);
  const manualKillActive = Boolean(latest?.manual_kill);
  const hardKillActive = Boolean(latest?.hard_kill);
  const actual: Record<Actuator, boolean> = { heater: heaterOn, pump: pumpOn };

  const commandsQuery = useQuery({
    queryKey: ['control-commands'],
    queryFn: fetchControlCommands,
    refetchInterval: 2000,
    retry: 1,
  });

  const setpointQuery = useQuery({
    queryKey: ['control-setpoint'],
    queryFn: fetchSetpoint,
    refetchInterval: 3000,
    retry: 1,
  });
  const targetC = setpointQuery.data?.setpoint_c ?? 125;

  // Tick once a second while something is waiting so timeouts surface.
  const waiting = pending.heater !== null || pending.pump !== null;
  useEffect(() => {
    if (!waiting) return undefined;
    const id = window.setInterval(() => {
      const tick = Date.now();
      setNow(tick);
      setPending((current) => {
        const expired = (item: PendingTarget | null) => item !== null && tick - item.since > PENDING_EXPIRY_MS;
        if (!expired(current.heater) && !expired(current.pump)) return current;
        return {
          heater: expired(current.heater) ? null : current.heater,
          pump: expired(current.pump) ? null : current.pump,
        };
      });
    }, 1000);
    return () => window.clearInterval(id);
  }, [waiting]);

  // Clear a pending target as soon as telemetry confirms it.
  useEffect(() => {
    setPending((current) => {
      let changed = false;
      const next = { ...current };
      (['heater', 'pump'] as Actuator[]).forEach((key) => {
        const item = current[key];
        if (item && item.target === actual[key]) {
          next[key] = null;
          changed = true;
        }
      });
      return changed ? next : current;
    });
  }, [heaterOn, pumpOn]);

  const mutation = useMutation({
    mutationFn: sendControl,
    onSuccess: (_result, { action, enabled }) => {
      const since = Date.now();
      setNow(since);
      setPending((current) => {
        if (action === 'heater') return { ...current, heater: { target: enabled, since } };
        if (action === 'pump') return { ...current, pump: { target: enabled, since } };
        if (action === 'power') return { heater: { target: enabled, since }, pump: { target: enabled, since } };
        // Emergency stop forces both off; releasing it does not restart anything.
        return enabled ? { heater: { target: false, since }, pump: { target: false, since } } : current;
      });
      queryClient.invalidateQueries({ queryKey: ['dashboard-data'] });
      queryClient.invalidateQueries({ queryKey: ['control-commands'] });
      queryClient.invalidateQueries({ queryKey: ['firmware-commands'] });
    },
  });

  const send = (action: ControlAction, enabled: boolean) => mutation.mutate({ action, enabled });
  const isSending = (action: ControlAction, enabled: boolean) =>
    mutation.isPending && mutation.variables?.action === action && mutation.variables?.enabled === enabled;

  const delivery = commandsQuery.data;
  const oldestPendingAge = secondsBetween(delivery?.server_time, delivery?.oldest_pending_at);
  const deliveryStalled = Boolean(delivery?.pending_count) && (oldestPendingAge ?? 0) >= DELIVERY_WARNING_S;
  const telemetryAge = secondsBetween(delivery?.server_time, latest?.created_at);
  const telemetryStale = latest === null || (telemetryAge !== null && telemetryAge > TELEMETRY_STALE_S);

  const unconfirmed = (['heater', 'pump'] as Actuator[]).filter((key) => {
    const item = pending[key];
    return item !== null && now - item.since > CONFIRM_TIMEOUT_MS;
  });

  const startBlocked = manualKillActive || hardKillActive;
  const errorMessage = mutation.error instanceof Error ? mutation.error.message : null;

  const actuatorCard = (key: Actuator, label: string, Icon: LucideIcon, detail: string) => {
    const item = pending[key];
    const isOn = actual[key];
    const stateLabel = item ? (item.target ? 'Turning on…' : 'Turning off…') : isOn ? 'On' : 'Off';
    const tone = item ? 'pending' : isOn ? 'on' : 'off';
    return (
      <div className={`actuator-card actuator-card--${key} actuator-card--${tone}`}>
        <div className="actuator-card__head">
          <Icon size={18} />
          <span className="actuator-card__name">{label}</span>
          <span className={`actuator-state actuator-state--${tone}`}>{stateLabel}</span>
        </div>
        <p className="actuator-card__detail">{detail}</p>
        <div className="actuator-card__buttons">
          <button
            className="safety-button safety-button--power-on"
            onClick={() => send(key, true)}
            disabled={startBlocked || isSending(key, true) || (isOn && !item)}
            title={startBlocked ? 'Release the emergency stop first' : undefined}
            type="button"
          >
            <Power size={16} />
            {isSending(key, true) ? 'Sending…' : `${label} On`}
          </button>
          <button
            className="safety-button safety-button--power-off"
            onClick={() => send(key, false)}
            disabled={isSending(key, false)}
            type="button"
          >
            <PowerOff size={16} />
            {isSending(key, false) ? 'Sending…' : `${label} Off`}
          </button>
        </div>
      </div>
    );
  };

  const heaterDetail = heaterOn
    ? `${modeLabel(latest?.mode)} · PWM ${formatNumber(latest?.heater_pwm, 0)}/255${latest?.heater_lockout ? ' · lockout' : ''}`
    : 'Regulates bath to setpoint when on';
  const pumpDetail = !pumpOn
    ? heaterOn
      ? `Doses only once the bath reaches ${formatNumber(targetC, 1)} C`
      : 'Runs its dosing cycle on its own when on'
    : latest?.pump_on
      ? `Pulsing · PWM ${formatNumber(latest?.motor_pwm, 0)}`
      : latest?.pump_allowed
        ? 'Enabled · waiting for next dosing pulse'
        : `Enabled · waiting for bath to reach ${formatNumber(targetC, 1)} C`;

  return (
    <section className={`panel safety-control-panel ${manualKillActive ? 'safety-control-panel--active' : ''}`}>
      <div className="panel__header">
        <div>
          <h2>Manual System Control</h2>
          <p>Run the heater and pump together or on their own, and set the target temperature. Arduino safety limits always apply.</p>
        </div>
        <ShieldAlert size={20} />
      </div>

      <div className="control-grid">
        {actuatorCard('heater', 'Heater', Flame, heaterDetail)}
        {actuatorCard('pump', 'Pump', RotateCcw, pumpDetail)}
        <SetpointControl setpoint={setpointQuery.data} controllerSetpointC={latest?.setpoint_c} heaterOn={heaterOn} />

        <div className="actuator-card actuator-card--system">
          <div className="actuator-card__head">
            <ShieldCheck size={18} />
            <span className="actuator-card__name">Whole System</span>
            <span className={`actuator-state actuator-state--${manualKillActive ? 'critical' : heaterOn || pumpOn ? 'on' : 'off'}`}>
              {manualKillActive ? 'Emergency stop' : heaterOn && pumpOn ? 'All on' : heaterOn || pumpOn ? 'Partly on' : 'All off'}
            </span>
          </div>
          <div className="actuator-card__buttons">
            <button
              className="safety-button safety-button--power-on"
              onClick={() => send('power', true)}
              disabled={startBlocked || isSending('power', true) || (heaterOn && pumpOn)}
              type="button"
            >
              <Power size={16} />
              {isSending('power', true) ? 'Sending…' : 'All On'}
            </button>
            <button
              className="safety-button safety-button--power-off"
              onClick={() => send('power', false)}
              disabled={isSending('power', false)}
              type="button"
            >
              <PowerOff size={16} />
              {isSending('power', false) ? 'Sending…' : 'All Off'}
            </button>
          </div>
          <div className="actuator-card__buttons">
            {manualKillActive ? (
              <button
                className="safety-button safety-button--release"
                onClick={() => send('kill', false)}
                disabled={isSending('kill', false)}
                type="button"
              >
                <Power size={16} />
                {isSending('kill', false) ? 'Sending…' : 'Release Emergency Stop'}
              </button>
            ) : (
              <button
                className="safety-button safety-button--kill"
                onClick={() => send('kill', true)}
                disabled={isSending('kill', true)}
                type="button"
              >
                <PowerOff size={16} />
                {isSending('kill', true) ? 'Sending…' : 'Emergency Stop'}
              </button>
            )}
          </div>
        </div>
      </div>

      <div className="safety-control-actions">
        {manualKillActive ? (
          <span className="safety-state critical">Emergency stop latched: release it, then turn equipment back on</span>
        ) : null}
        {hardKillActive ? <span className="safety-state critical">Over-temperature hard kill active</span> : null}
        {telemetryStale ? (
          <span className="safety-error">
            {latest === null
              ? 'No telemetry from the controller: on/off state is unknown'
              : `Telemetry is ${Math.round(telemetryAge ?? 0)} s old: state shown may be out of date`}
          </span>
        ) : null}
        {deliveryStalled ? (
          <span className="safety-error">
            {delivery?.pending_count} command{delivery?.pending_count === 1 ? '' : 's'} waiting {Math.round(oldestPendingAge ?? 0)} s for the NUC gateway: check that it is running
          </span>
        ) : null}
        {unconfirmed.length > 0 && !deliveryStalled ? (
          <span className="safety-error">
            {unconfirmed.map((key) => (key === 'heater' ? 'Heater' : 'Pump')).join(' and ')} change not confirmed by the controller yet
          </span>
        ) : null}
        {errorMessage ? <span className="safety-error">{errorMessage}</span> : null}
      </div>
    </section>
  );
}
