#include "platform/windows/windows_annotation_upload.hpp"
#include "test_support.hpp"

using namespace hdrshot;

namespace {
AnnotationPixelPlan preview_plan() {
  AnnotationOwnedSpan edge{1,2,4,{2},0,{},true};
  edge.edge_samples.assign(4, {.25F,.25F,.25F,0.F});
  edge.preview_unmarked_weights = {.75F,.5F,.25F,0.F};
  AnnotationPixelPlan plan{2,{8,3},{},{{0,0,2,{1},0xffffff},edge,{1,6,2,{1},0xffffff}}};
  plan.fill_source_gaps();
  return plan;
}

void upload_is_private_to_the_presenter() {
  auto plan = preview_plan();
  const auto original = plan;
  auto preview = prepare_windows_preview_upload(plan);
  auto ordinary = prepare_windows_annotation_upload(plan);
  HDRSHOT_CHECK(preview && ordinary && plan == original);
  const auto& image = preview.value();
  HDRSHOT_CHECK(image.indices.size()==24 && image.samples.size()==5);
  HDRSHOT_CHECK(image.indices[0] == image.indices[15] && image.indices[0] != 0);
  HDRSHOT_CHECK(image.samples[image.indices[0]-1][3] == 0.F);
  HDRSHOT_CHECK(image.indices[9] == 0 && image.indices[16] == 0);
  for (std::size_t i=0; i<4; ++i) {
    const auto index = image.indices[10+i];
    HDRSHOT_CHECK(index && index <= image.samples.size());
    const auto& pixel = image.samples[index-1];
    HDRSHOT_CHECK(pixel[0] == .25F && pixel[3] == float(3-i) / 4.F);
    HDRSHOT_CHECK(ordinary.value().samples[index-1][3] == 0.F);
    HDRSHOT_CHECK(pixel[0] - .125F * pixel[3] == .15625F + float(i) * .03125F);
  }
}

void invalid_or_unresolved_samples_are_rejected() {
  auto plan = preview_plan();
  plan.annotation_owned_spans[1].preview_unmarked_weights.pop_back();
  HDRSHOT_CHECK(!prepare_windows_preview_upload(plan));
  plan = preview_plan();
  auto& edge = plan.annotation_owned_spans[1];
  edge.clean_composited = false;
  edge.preview_unmarked_weights.clear();
  for (auto& sample : edge.edge_samples) sample[3] = .5F;
  HDRSHOT_CHECK(prepare_windows_annotation_upload(plan).has_value());
  HDRSHOT_CHECK(!prepare_windows_preview_upload(plan));
}
}  // namespace

int main() {
  return test::run({
      {"Windows signed preview upload leaves the export path intact", upload_is_private_to_the_presenter},
      {"Windows preview requires validated clean samples", invalid_or_unresolved_samples_are_rejected},
  });
}
