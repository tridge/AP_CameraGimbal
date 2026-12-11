import { finite } from './time.js';

/** A ground distance as text: metres below 1 km, else kilometres. */
export function distanceText(metres) {
  if (!finite(metres)) return '—';
  const roundedMetres = Number(metres.toFixed(metres < 100 ? 1 : 0));
  if (roundedMetres < 1000) return `${roundedMetres.toFixed(roundedMetres < 100 ? 1 : 0)} m`;
  const kilometres = metres / 1000,
    roundedKilometres = Number(kilometres.toFixed(kilometres < 10 ? 3 : 2));
  return `${roundedKilometres.toFixed(roundedKilometres < 10 ? 3 : 2)} km`;
}

/** What the measuring tool shows for {points, totalM, lastM, climbM}: climbM is the height of
 * the last point above the first, null where terrain is unknown. */
export function measureText(measure) {
  if (!measure?.points) return 'click the map to start';
  if (measure.points === 1) return 'click the next point';
  const parts = [distanceText(measure.totalM)];
  if (measure.points > 2) parts.push(`last leg ${distanceText(measure.lastM)}`);
  if (finite(measure.climbM)) {
    const climb = Number(measure.climbM.toFixed(0));
    parts.push(`${climb < 0 ? '−' : climb > 0 ? '+' : ''}${Math.abs(climb)} m height`);
  }
  return parts.join(' · ');
}
