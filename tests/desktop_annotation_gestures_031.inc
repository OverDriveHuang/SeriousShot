void send_escape_to(QWidget* target, bool repeat = false, QEvent::Type type = QEvent::KeyPress) {
  QKeyEvent event(type, Qt::Key_Escape, Qt::NoModifier, QString{}, repeat);
  QApplication::sendEvent(target, &event);
}

// Simulated desktop geometry only. Both panels share one document, and a
// backend may deliver the last event either to the grabber or to its peer.
void desktop_annotation_gestures_031() {
  for (bool native_pixels : {false, true}) {
    // Keep the production toolbar below the selection on both layouts.
    // A shorter panel puts the property controls on the rotation target.
    DesktopFixture f(native_pixels, false, DesktopFixture::History::single, nullptr, {}, {500, 400});
    auto* left = f.editors[0];
    auto* right = f.editors[1];
    const double right_y = native_pixels ? 144. : 120.;
    f.drag(0, {200, 20}, {760, 220});
    const auto plan = f.left.current_desktop_plan();
    HDRSHOT_CHECK(plan && plan->pieces.size() == 2);
    f.key(1, Qt::Key_2);
    f.drag(0, {420, 80}, {580, 160});
    HDRSHOT_CHECK(left->annotations().objects.size() == 1);
    const auto id = left->annotations().objects.front().id;
    f.key(0, Qt::Key_A);
    HDRSHOT_CHECK(left->findChild<QToolButton*>("toolSelect")->isChecked());
    HDRSHOT_CHECK(left->annotations().selected_object_id == id);
    HDRSHOT_CHECK(left->childAt(QPoint(400, 120)) == nullptr);
    f.pointer(0, QEvent::MouseMove, {400, 120});
    HDRSHOT_CHECK(left->cursor().shape() == Qt::BitmapCursor);
    f.drag(0, {400, 120}, {420, 80});
    const auto rotated = left->annotations().objects.front();
    HDRSHOT_CHECK(rotated.id == id && rotated.transform.rotation_radians > .4);
    f.key(0, Qt::Key_4);
    HDRSHOT_CHECK(!left->annotations().selected_object_id);
    HDRSHOT_CHECK(left->childAt(QPoint(480, 120)) == nullptr);
    f.pointer(0, QEvent::MouseMove, {400, 120});
    HDRSHOT_CHECK(left->cursor().shape() == Qt::CrossCursor);
    f.pointer(0, QEvent::MouseButtonPress, {480, 120});
    f.pointer(1, QEvent::MouseMove, {30, right_y});
    HDRSHOT_CHECK(left->annotation_gesture_active() && !right->annotation_gesture_active());
    HDRSHOT_CHECK(left->annotations().objects.front() == rotated);
    f.key(1, Qt::Key_R);
    f.key(1, Qt::Key_5);
    f.key(1, Qt::Key_Return);
    HDRSHOT_CHECK(!f.exported && *f.left.current_desktop_plan() == *plan);
    f.pointer(1, QEvent::MouseButtonRelease, {40, right_y});
    HDRSHOT_CHECK(!left->annotation_gesture_active() && right->annotations().objects.empty());
    HDRSHOT_CHECK(left->annotations().selected_object_id == id && left->annotations().objects.size() == 1);
    const auto moved = left->annotations().objects.front();
    HDRSHOT_CHECK(moved.transform.rotation_radians == rotated.transform.rotation_radians);
    // (-20 -> +40) * 2 canvas px, or (-30 -> +50) native desktop px.
    HDRSHOT_CHECK(moved.bounds.x == rotated.bounds.x + (native_pixels ? 80 : 120));
    HDRSHOT_CHECK(moved.bounds.y == rotated.bounds.y && moved.bounds.width == rotated.bounds.width);
    HDRSHOT_CHECK(left->findChild<QToolButton*>("toolArrow")->isChecked());
    f.pointer(1, QEvent::MouseMove, {40, right_y});
    HDRSHOT_CHECK(right->cursor().shape() == Qt::SizeAllCursor);
    // Keyboard focus is still on the left panel. No mouse move between
    // these edges: the passive panel must preview the very next press.
    f.key(0, Qt::Key_Alt);
    HDRSHOT_CHECK(right->cursor().shape() == Qt::CrossCursor);
    QKeyEvent alt_up(QEvent::KeyRelease, Qt::Key_Alt, Qt::AltModifier);
    QApplication::sendEvent(left, &alt_up);
    HDRSHOT_CHECK(right->cursor().shape() == Qt::SizeAllCursor);
    HDRSHOT_CHECK(left->annotations().objects.front() == moved && right->annotations().objects.empty());
    QMouseEvent alt_press(QEvent::MouseButtonPress, QPointF(40, right_y), QPointF(40, right_y),
                          Qt::LeftButton, Qt::LeftButton, Qt::AltModifier);
    QApplication::sendEvent(right, &alt_press);
    HDRSHOT_CHECK(right->annotation_gesture_active() && left->annotations().objects.empty());
    HDRSHOT_CHECK(right->annotations().selected_object_id == id);
    f.pointer(1, QEvent::MouseButtonRelease, {-40, right_y});
    HDRSHOT_CHECK(right->annotations().objects.size() == 2 && right->annotations().objects.front() == moved);
    const auto& arrow = right->annotations().objects.back();
    HDRSHOT_CHECK(arrow.kind == AnnotationKind::arrow && arrow.arrow_geometry);
    HDRSHOT_CHECK(arrow.arrow_geometry->start.x == (native_pixels ? 500 : 680));
    HDRSHOT_CHECK(arrow.arrow_geometry->end.x == (native_pixels ? 400 : 520));
    HDRSHOT_CHECK(arrow.arrow_geometry->start.y == arrow.arrow_geometry->end.y);
    f.key(0, Qt::Key_Z, Qt::ControlModifier);
    HDRSHOT_CHECK(right->annotations().objects.size() == 1 && right->annotations().objects.front() == moved);
    f.key(0, Qt::Key_Z, Qt::ControlModifier);
    HDRSHOT_CHECK(right->annotations().objects.front() == rotated);
    // Two logical pixels on the left, then just under two or exactly two
    // on the right. The native-pixel case crosses between 150% and 125%.
    f.pointer(0, QEvent::MouseButtonPress, {498, 120});
    f.pointer(1, QEvent::MouseButtonRelease, {1.99, right_y});
    HDRSHOT_CHECK(left->annotations().objects.front() == rotated && left->annotations().redo_available);
    f.pointer(0, QEvent::MouseButtonPress, {498, 120});
    f.pointer(1, QEvent::MouseButtonRelease, {2, right_y});
    HDRSHOT_CHECK(left->annotations().objects.front().bounds.x ==
                   rotated.bounds.x + (native_pixels ? 5 : 8));
    HDRSHOT_CHECK(!left->annotations().redo_available);
    const auto before = left->annotations();
    f.pointer(0, QEvent::MouseButtonPress, {480, 120});
    f.pointer(1, QEvent::MouseMove, {50, right_y});
    f.key(1, Qt::Key_Escape);
    f.pointer(1, QEvent::MouseButtonRelease, {50, right_y});
    send_escape_to(&f.right, true);
    send_escape_to(left, false, QEvent::KeyRelease);
    HDRSHOT_CHECK(!left->annotation_gesture_active() && left->annotations() == before);
    HDRSHOT_CHECK(f.left.isVisible() && f.right.isVisible() && !f.exported);
    f.pointer(0, QEvent::MouseButtonPress, {480, 120});
    QEvent ungrab(QEvent::UngrabMouse);
    QApplication::sendEvent(&f.left, &ungrab);
    f.pointer(0, QEvent::MouseButtonRelease, {620, 120});
    HDRSHOT_CHECK(!left->annotation_gesture_active() && left->annotations() == before);
    // The next press can arrive at the passive panel or its editor. Clear
    // only the owner's handles and keep both sides of the history usable.
    f.key(1, Qt::Key_Z, Qt::ControlModifier);
    const auto undone = left->annotations();
    HDRSHOT_CHECK(undone.selected_object_id == id && undone.undo_available && undone.redo_available);
    if (native_pixels) send_escape_to(right);
    else send_escape_to(&f.right);
    send_escape_to(left, true);
    send_escape_to(&f.right, true);
    send_escape_to(left, false, QEvent::KeyRelease);
    HDRSHOT_CHECK(!left->annotations().selected_object_id && left->annotations().objects == undone.objects);
    HDRSHOT_CHECK(left->annotations().undo_available && left->annotations().redo_available);
    HDRSHOT_CHECK(right->annotations().objects.empty() && left->findChild<QToolButton*>("toolArrow")->isChecked());
    HDRSHOT_CHECK(f.left.isVisible() && f.right.isVisible() && !f.exported);
    HDRSHOT_CHECK(f.left.current_desktop_plan() && *f.left.current_desktop_plan() == *plan);
    left->findChild<QToolButton*>("actionRedo")->click();
    HDRSHOT_CHECK(left->annotations().objects == before.objects);
    f.key(1, Qt::Key_Z, Qt::ControlModifier);
    HDRSHOT_CHECK(left->annotations().objects == undone.objects);
  }

  // A short text frame uses an 80-DIP minimum. The previous text object's
  // fixed scale belongs to that object, even when it survives a handoff.
  struct ShortText final : TextRasterizerPort {
    Result<TextMetrics, Error> measure(const TextMeasureRequest&) override {
      return Result<TextMetrics, Error>::success({{12, 20}, "fixture"});
    }
    Result<TextCoverageMask, Error> rasterize(const TextRasterRequest& r) override {
      const auto size = r.mask_size_px;
      std::vector<std::uint8_t> mask(std::size_t(size.width) * std::size_t(size.height), 128);
      return Result<TextCoverageMask, Error>::success({r.object_id, size, std::move(mask), "fixture"});
    }
  };
  for (bool keep_selected : {false, true}) {
    DesktopFixture f(true, false, DesktopFixture::History::single, nullptr,
                     std::make_shared<ShortText>(), {500, 400});
    const auto commit = [](OverlayEditorWidget* editor, const QString& value) {
      auto* input = editor->findChild<QLineEdit*>("annotationTextEditor");
      HDRSHOT_CHECK(input && input->isVisible() && input->width() == 80);
      input->setText(value);
      QKeyEvent down(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
      QApplication::sendEvent(input, &down);
      QKeyEvent up(QEvent::KeyRelease, Qt::Key_Return, Qt::NoModifier);
      QApplication::sendEvent(editor, &up);
      HDRSHOT_CHECK(!editor->editing_text());
    };
    auto* left = f.editors[0];
    auto* right = f.editors[1];
    f.drag(0, {200, 20}, {760, 220});
    f.key(1, Qt::Key_5);
    f.drag(0, {280, 84}, {300, 100});
    commit(left, QStringLiteral("a"));
    HDRSHOT_CHECK(left->annotations().objects.size() == 1);
    const auto old = left->annotations().objects.front();
    HDRSHOT_CHECK(old.fixed_pixels_per_dip == 1.5 && old.bounds.width == 120);
    HDRSHOT_CHECK(left->annotations().selected_object_id == old.id);
    if (!keep_selected) {
      f.key(0, Qt::Key_1);
      f.key(0, Qt::Key_5);
    }
    HDRSHOT_CHECK(right->childAt(QPoint(120, 120)) == nullptr);
    f.pointer(1, QEvent::MouseButtonPress, {120, 120});
    HDRSHOT_CHECK(right->annotation_gesture_active() && left->annotations().objects.empty());
    HDRSHOT_CHECK(right->annotations().selected_object_id ==
                  (keep_selected ? std::optional{old.id} : std::nullopt));
    f.pointer(1, QEvent::MouseMove, {140, 136});
    f.pointer(1, QEvent::MouseButtonRelease, {140, 136});
    HDRSHOT_CHECK(!right->annotations().selected_object_id && !f.exported);
    commit(right, QStringLiteral("b"));
    const auto& objects = right->annotations().objects;
    HDRSHOT_CHECK(objects.size() == 2 && objects.front() == old);
    HDRSHOT_CHECK(objects.back().text == "b" && objects.back().fixed_pixels_per_dip == 1.25);
    HDRSHOT_CHECK(objects.back().bounds == (PixelRect{600, 120, 100, 50}));
    HDRSHOT_CHECK(right->annotations().selected_object_id == objects.back().id && !f.exported);
  }
}
