/** Lets the picture-in-picture inset be dragged about the video stage. */

const MARGIN = 8;
const DRAG_PIXELS = 5;
// A click belongs to the drag whose release it follows within this long, by the events' own
// times, which a busy page does not stretch.
const CLICK_MS = 400;
// the part of the room one press of an arrow key moves the inset
const KEY_STEP = 0.05;

// a place that is not a number, as from damaged storage, is the default corner
const clamp = (value) => (Number.isFinite(value) ? Math.min(1, Math.max(0, value)) : 1);

/**
 * The inset's right and bottom offsets for a place given as fractions of the room the stage
 * has for it: {x: 1, y: 1} is the lower right corner, {x: 0, y: 0} the upper left.
 */
export function insetOffsets(place, stage, inset) {
  const roomX = Math.max(0, stage.width - inset.width - 2 * MARGIN),
    roomY = Math.max(0, stage.height - inset.height - 2 * MARGIN);
  return {
    right: MARGIN + (1 - clamp(place.x)) * roomX,
    bottom: MARGIN + (1 - clamp(place.y)) * roomY,
  };
}

/** Convert stage-relative pixel coordinates to a place, keeping it when there is no room. */
export function placeAt(left, top, stage, inset, fallback) {
  const roomX = stage.width - inset.width - 2 * MARGIN,
    roomY = stage.height - inset.height - 2 * MARGIN;
  return {
    x: roomX > 0 ? clamp((left - MARGIN) / roomX) : fallback.x,
    y: roomY > 0 ? clamp((top - MARGIN) / roomY) : fallback.y,
  };
}

/**
 * Makes inset draggable within stage. load() gives the saved place or null, save(place)
 * keeps it. Returns {layout, dragged, nudge}: layout() puts the inset where it belongs, for
 * a stage or inset that has changed size; dragged(click) is true once, for the click event
 * that ends a drag, so it can be told from a plain click; nudge(dx, dy) moves the inset by
 * that many steps, for the arrow keys.
 */
export function draggableInset(inset, stage, { load = () => null, save = () => {} } = {}) {
  const saved = load();
  let place = { x: clamp(saved?.x ?? 1), y: clamp(saved?.y ?? 1) },
    drag = null,
    // the time of the release that ended a drag, until its click comes; a touch drag has none
    draggedAt = null;
  const sizes = () => [
    { width: stage.clientWidth, height: stage.clientHeight },
    { width: inset.offsetWidth, height: inset.offsetHeight },
  ];
  const layout = () => {
    const [room, shown] = sizes();
    const size = drag && !shown.width ? drag.inset : shown;
    if (drag?.moved) {
      const rect = stage.getBoundingClientRect();
      place = placeAt(
        drag.clientX - drag.offsetX - rect.left - stage.clientLeft,
        drag.clientY - drag.offsetY - rect.top - stage.clientTop,
        room,
        size,
        drag.place,
      );
    }
    const { right, bottom } = insetOffsets(place, room, size);
    inset.style.right = `${right}px`;
    inset.style.bottom = `${bottom}px`;
  };
  inset.addEventListener('pointerdown', (event) => {
    // a second finger does not take the inset from the first
    if (event.button !== 0 || drag) return;
    draggedAt = null;
    // the inset's size as the drag begins, for one hidden while it is held
    const rect = inset.getBoundingClientRect();
    drag = {
      id: event.pointerId,
      x: event.clientX,
      y: event.clientY,
      offsetX: event.clientX - rect.left,
      offsetY: event.clientY - rect.top,
      place,
      inset: sizes()[1],
      moved: false,
    };
    inset.setPointerCapture?.(event.pointerId);
  });
  const move = (event) => {
    if (!drag || event.pointerId !== drag.id) return;
    const dx = event.clientX - drag.x,
      dy = event.clientY - drag.y;
    if (!drag.moved && Math.hypot(dx, dy) < DRAG_PIXELS) return;
    drag.moved = true;
    inset.classList.add('dragging');
    drag.clientX = event.clientX;
    drag.clientY = event.clientY;
    layout();
  };
  const end = (event) => {
    if (!drag || event.pointerId !== drag.id) return;
    if (event.type === 'pointerup') {
      // the release may be further on than the last move reported
      move(event);
      if (drag.moved) {
        draggedAt = event.timeStamp;
        save(place);
        stage.focus({ preventScroll: true });
      }
    } else if (drag.moved) {
      // cancelled, or the pointer was taken from the inset: back where it was
      place = drag.place;
      drag = null;
      layout();
    }
    drag = null;
    inset.classList.remove('dragging');
  };
  inset.addEventListener('pointermove', move);
  inset.addEventListener('pointerup', end);
  inset.addEventListener('pointercancel', end);
  // after a release this finds no drag; without one, the release went elsewhere
  inset.addEventListener('lostpointercapture', end);
  layout();
  return {
    layout,
    dragged(click) {
      const result = draggedAt !== null && click.timeStamp - draggedAt < CLICK_MS;
      draggedAt = null;
      return result;
    },
    nudge(dx, dy) {
      // not while it is being dragged: a cancelled drag would leave the step saved
      if (drag) return;
      place = { x: clamp(place.x + dx * KEY_STEP), y: clamp(place.y + dy * KEY_STEP) };
      layout();
      save(place);
    },
  };
}
