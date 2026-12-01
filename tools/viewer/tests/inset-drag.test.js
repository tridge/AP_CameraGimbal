import assert from 'node:assert/strict';
import test from 'node:test';
import { draggableInset, insetOffsets, placeAt } from '../src/ui/inset-drag.js';

const stage = { width: 816, height: 516 },
  inset = { width: 200, height: 100 };

test('the inset is placed by fractions of the room the stage has for it', () => {
  assert.deepEqual(insetOffsets({ x: 1, y: 1 }, stage, inset), { right: 8, bottom: 8 });
  assert.deepEqual(insetOffsets({ x: 0, y: 0 }, stage, inset), { right: 608, bottom: 408 });
  assert.deepEqual(insetOffsets({ x: 0.5, y: 2 }, stage, inset), { right: 308, bottom: 8 });
  // a stage too small for it keeps it at the margin
  assert.deepEqual(insetOffsets({ x: 0, y: 0 }, { width: 100, height: 50 }, inset), {
    right: 8,
    bottom: 8,
  });
  assert.deepEqual(placeAt(308, 308, stage, inset, {}), { x: 0.5, y: 0.75 });
  assert.deepEqual(placeAt(-5000, 500, stage, inset, {}), { x: 0, y: 1 });
  assert.deepEqual(placeAt(50, 50, { width: 100, height: 50 }, inset, { x: 0.3, y: 0.3 }), {
    x: 0.3,
    y: 0.3,
  });
});

function elements() {
  const handlers = {},
    classes = new Set();
  const container = {
    clientWidth: stage.width,
    clientHeight: stage.height,
    clientLeft: 0,
    clientTop: 0,
    getBoundingClientRect: () => ({ left: 0, top: 0 }),
    focus() {},
  };
  return {
    stage: container,
    inset: {
      offsetWidth: inset.width,
      offsetHeight: inset.height,
      style: {},
      getBoundingClientRect() {
        return {
          left: container.clientWidth - this.offsetWidth - parseFloat(this.style.right),
          top: container.clientHeight - this.offsetHeight - parseFloat(this.style.bottom),
        };
      },
      classList: { add: (c) => classes.add(c), remove: (c) => classes.delete(c) },
      addEventListener: (type, handler) => (handlers[type] = handler),
      setPointerCapture() {},
    },
    classes,
    fire: (type, x, y, more = {}) =>
      handlers[type]({
        type,
        button: 0,
        pointerId: 1,
        clientX: x,
        clientY: y,
        timeStamp: 0,
        ...more,
      }),
  };
}

test('a drag moves the inset and is kept; a click is not a drag', () => {
  const page = elements(),
    saved = [];
  const place = draggableInset(page.inset, page.stage, {
    load: () => ({ x: 1, y: 1 }),
    save: (p) => saved.push(p),
  });
  // the click that follows a release at once, as its event says, however late it is handled
  const click = (timeStamp = 10) => ({ timeStamp });
  assert.deepEqual(page.inset.style, { right: '8px', bottom: '8px' });
  // a press and release with a wobble of the pointer is a click
  page.fire('pointerdown', 700, 400);
  page.fire('pointermove', 702, 401);
  page.fire('pointerup', 702, 401);
  assert.equal(place.dragged(click()), false);
  assert.deepEqual(saved, []);
  page.fire('pointerdown', 700, 400);
  page.fire('pointermove', 400, 300);
  assert.ok(page.classes.has('dragging'));
  assert.deepEqual(page.inset.style, { right: '308px', bottom: '108px' });
  // another pointer does not move it, nor take it over
  page.fire('pointermove', 0, 0, { pointerId: 2 });
  page.fire('pointerdown', 10, 10, { pointerId: 2 });
  page.fire('pointermove', 600, 380, { pointerId: 2 });
  page.fire('pointerup', 600, 380, { pointerId: 2 });
  assert.deepEqual(page.inset.style, { right: '308px', bottom: '108px' });
  assert.deepEqual(saved, []);
  page.fire('pointerup', 400, 300);
  assert.equal(page.classes.has('dragging'), false);
  assert.deepEqual(saved, [{ x: 0.5, y: 0.75 }]);
  assert.equal(place.dragged(click()), true);
  assert.equal(place.dragged(click()), false, 'told once');
  // a touch drag has no click: a tap or key press some time later is not swallowed
  page.fire('pointerdown', 400, 300);
  page.fire('pointermove', 420, 300);
  page.fire('pointermove', 400, 300);
  page.fire('pointerup', 400, 300);
  assert.equal(place.dragged(click(2000)), false);
  // nor is the click of a press that follows a drag at once
  page.fire('pointerdown', 400, 300);
  page.fire('pointermove', 420, 300);
  page.fire('pointermove', 400, 300);
  page.fire('pointerup', 400, 300);
  page.fire('pointerdown', 400, 300);
  page.fire('pointerup', 400, 300);
  assert.equal(place.dragged(click()), false);
  // the release is further on than the last move reported: it is where the inset goes
  page.fire('pointerdown', 400, 300);
  page.fire('pointermove', 410, 300);
  page.fire('pointerup', 460, 325);
  assert.deepEqual(page.inset.style, { right: '248px', bottom: '83px' });
  assert.equal(place.dragged(click()), true);
  page.fire('pointerdown', 460, 325);
  page.fire('pointerup', 400, 300);
  assert.deepEqual(page.inset.style, { right: '308px', bottom: '108px' });
  place.dragged(click());
  // the pointer is taken from the inset mid-drag: back where it was, and it can be dragged again
  page.fire('pointerdown', 400, 300);
  page.fire('pointermove', 300, 200);
  page.fire('lostpointercapture', 300, 200);
  assert.deepEqual(page.inset.style, { right: '308px', bottom: '108px' });
  assert.equal(page.classes.has('dragging'), false);
  assert.equal(place.dragged(click()), false);
  // the capture that goes with an ordinary release changes nothing
  page.fire('lostpointercapture', 0, 0);
  // the stage grows during a drag: the inset keeps to the pointer in the room there is now
  page.fire('pointerdown', 400, 300);
  page.stage.clientWidth = 1416;
  page.fire('pointermove', 700, 300);
  assert.deepEqual(page.inset.style, { right: '608px', bottom: '108px' });
  page.stage.clientWidth += 100;
  place.layout();
  assert.deepEqual(page.inset.style, { right: '708px', bottom: '108px' });
  // the inset is hidden while held: its size is as it was when the drag began
  page.inset.offsetWidth = page.inset.offsetHeight = 0;
  page.fire('pointermove', 1000, 300);
  page.inset.offsetWidth = inset.width;
  page.inset.offsetHeight = inset.height;
  // an arrow key during a drag does nothing, so a cancel leaves nothing saved
  place.nudge(1, 0);
  page.fire('pointercancel', 1000, 300);
  page.stage.clientWidth = stage.width;
  place.layout();
  assert.deepEqual(page.inset.style, { right: '308px', bottom: '108px' });
  // a drag that is cancelled goes back
  page.fire('pointerdown', 400, 300);
  page.fire('pointermove', 500, 350);
  page.fire('pointercancel', 500, 350);
  assert.deepEqual(page.inset.style, { right: '308px', bottom: '108px' });
  assert.equal(saved.length, 5);
  // the arrow keys move it a step at a time, and that is kept
  place.nudge(-1, 0);
  place.nudge(0, 1);
  assert.deepEqual(saved.at(-1), { x: 0.45, y: 0.8 });
  for (let i = 0; i < 30; i++) place.nudge(1, -1);
  assert.deepEqual(saved.at(-1), { x: 1, y: 0 });
  place.nudge(-10, 15);
  assert.deepEqual(saved.at(-1), { x: 0.5, y: 0.75 });
  // the stage changes size: the same fractions of the new room
  page.stage.clientWidth = 1416;
  place.layout();
  assert.deepEqual(page.inset.style, { right: '608px', bottom: '108px' });
});

test('a saved place outside the stage, or none, is brought within it', () => {
  for (const [load, want] of [
    [() => null, { right: '8px', bottom: '8px' }],
    [() => ({ x: -3, y: 9 }), { right: '608px', bottom: '8px' }],
    [() => ({ x: 'left', y: NaN }), { right: '8px', bottom: '8px' }],
  ]) {
    const page = elements();
    draggableInset(page.inset, page.stage, { load });
    assert.deepEqual(page.inset.style, want);
  }
});
