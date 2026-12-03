///|
test "IME event codes decode to preedit/commit/cancel" {
  assert_eq(
    event_from_code(0, 11, 0x306B, 0, 0),
    Some(Event::ImePreedit("に")),
  )
  assert_eq(event_from_code(0, 12, 0, 0, 0), Some(Event::ImePreeditClear))
  assert_eq(event_from_code(0, 13, 0x65E5, 0, 0), Some(Event::ImeCommit("日")))
  assert_eq(event_from_code(0, 14, 0, 0, 0), Some(Event::ImeCancel))
  assert_eq(event_from_code(0, 10, 65, 0, 0), Some(Event::TextInput("A")))
}

///|
test "unknown event codes are dropped, not reported as a close request" {
  // Android emits 15..21 (touch + lifecycle) on the same queue; decoding them
  // as CloseRequested tore the window down on the first touch.
  assert_eq(event_from_code(0, 15, 0, 1, 2), None)
  assert_eq(event_from_code(0, 18, 0, 0, 0), None)
  assert_eq(event_from_code(0, 21, 0, 0, 0), None)
  assert_eq(event_from_code(0, 999, 0, 0, 0), None)
}

///|
test "key codes round-trip through keysyms" {
  let keys = [
    KeyCode::Escape,
    KeyCode::Return,
    KeyCode::Tab,
    KeyCode::Space,
    KeyCode::Left,
    KeyCode::Up,
    KeyCode::Right,
    KeyCode::Down,
    KeyCode::Home,
    KeyCode::End,
    KeyCode::PageUp,
    KeyCode::PageDown,
    KeyCode::Insert,
    KeyCode::Delete,
    KeyCode::Num0,
    KeyCode::Num9,
    KeyCode::A,
    KeyCode::Z,
    KeyCode::F1,
    KeyCode::F12,
    KeyCode::LShift,
    KeyCode::RAlt,
  ]
  for k in keys {
    assert_eq(KeyCode::from_keysym(k.to_keysym()), k)
  }
  assert_eq(KeyCode::from_keysym(0x1234), KeyCode::Unknown(0x1234))
  assert_eq(KeyCode::Unknown(0x1234).to_keysym(), 0x1234)
}

///|
test "key events decode to typed key codes and modifiers" {
  // kind 3 = KeyDown, keysym 0x0073 = 's', mask 5 = Shift | Ctrl.
  match event_from_code(0, 3, 0x0073, 5, 0) {
    Some(Event::KeyDown(key, mods)) => {
      assert_eq(key, KeyCode::S)
      assert_true(mods.shift)
      assert_true(mods.ctrl)
      assert_true(!mods.alt)
      assert_eq(mods.bits(), 5)
    }
    _ => fail("expected KeyDown")
  }
  match event_from_code(0, 4, 0xff1b, 0, 0) {
    Some(Event::KeyUp(key, mods)) => {
      assert_eq(key, KeyCode::Escape)
      assert_true(mods.is_empty())
    }
    _ => fail("expected KeyUp")
  }
}

///|
test "modifier masks map to named fields" {
  assert_eq(Modifiers::from_bits(0), Modifiers::none())
  assert_eq(Modifiers::new(shift=true, alt=true).bits(), 9)
  assert_true(Modifiers::from_bits(64).super_key)
  assert_true(!Modifiers::from_bits(2).shift)
}

///|
test "mouse events decode to typed buttons" {
  match event_from_code(0, 6, 1, 10, 20) {
    Some(Event::MouseDown(button, x, y)) => {
      assert_eq(button, MouseButton::Left)
      assert_eq(x, 10)
      assert_eq(y, 20)
    }
    _ => fail("expected MouseDown")
  }
  assert_eq(MouseButton::from_index(3), MouseButton::Right)
  assert_eq(MouseButton::from_index(9), MouseButton::Other(9))
  assert_eq(MouseButton::Right.index(), 3)
}

///|
test "window desc carries size and title" {
  let desc = WindowDesc::new(800, 600, "demo")
  assert_eq(desc.width, 800)
  assert_eq(desc.height, 600)
  assert_eq(desc.title, "demo")
}

///|
test "C strings round-trip as UTF-8, non-ASCII included" {
  // Reading used to widen bytes one-to-one, so every non-ASCII byte became its
  // own U+00XX code unit (mojibake for every clipboard string).
  for
    s in [
      "", "tycho", "中文剪贴板", "日本語のテキスト", "emoji 😀 ok",
    ] {
    let p = cstr(s)
    let back = read_cstr(p)
    free_cstr(p)
    assert_eq(back, s)
  }
}

// Self test for the shared event ring in `window_common.h`. Declared here (not
// in window.mbt) so it is only referenced from tests.

///|
extern "c" fn ring_selftest_ffi() -> Int32 = "tycho_win_test_event_ring"

///|
test "native event ring coalesces, prioritises lifecycle, pools text" {
  // Covers window_common.h: MouseMove/Resized coalescing, keeping
  // SurfaceDestroyed when the ring is full, and the text pool encoding.
  assert_eq(ring_selftest_ffi(), 1023)
}
