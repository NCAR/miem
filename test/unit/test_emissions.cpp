// Copyright (C) 2026 University Corporation for Atmospheric Research
// SPDX-License-Identifier: Apache-2.0
//
// Emissions runtime tests: HEMCO category/hierarchy aggregation,
// per-source scaling, and per-sector diagnostics.  Modules are assembled
// with EmissionsBuilder.  Uses synthetic NetCDF files because
// OfflineEmissionSource is the only v1 source path.

#include "synthetic_nc.hpp"

#include <miem/emissions.hpp>
#include <miem/emissions_builder.hpp>
#include <miem/emissions_state.hpp>
#include <miem/source_types.hpp>
#include <miem/util/error.hpp>
#include <miem/util/miem_exception.hpp>
#include <miem/util/types.hpp>

#include <gtest/gtest.h>

#include <limits>
#include <string>
#include <type_traits>
#include <vector>

using namespace miem;
using miem_test::CreateTestNetCDF;
using miem_test::CreateUptempoTestNetCDF;
using miem_test::TempDir;
using miem_test::UptempoNcOptions;

namespace
{

  // Precision-aware tolerance: tight under double, relaxed under float.
  constexpr double kFluxTol = std::is_same_v<miem::Real, double> ? 1.0e-22 : 1.0e-15;

  // Helper: write a single-species two-time-step file (constant in time).
  std::string
  MakeFile(const TempDir& dir, const std::string& name, int n_cells, double flux_value, const std::string& species = "NOx")
  {
    const std::string path = dir.File(name);
    std::vector<double> data(2 * n_cells, flux_value);
    CreateTestNetCDF(
        path,
        /*n_times=*/2,
        n_cells,
        /*time_values=*/{ 0.0, 3600.0 },
        /*species=*/{ species },
        /*flux_data=*/{ data });
    return path;
  }

  Source MakeSource(
      const std::string& name,
      const std::string& path,
      int category,
      int hierarchy,
      const std::string& sector = "",
      double scaling = 1.0)
  {
    Source src;
    src.name_ = name;
    src.file_pattern_ = path;
    src.convention_ = "eccad";
    src.category_ = category;
    src.hierarchy_ = hierarchy;
    src.sector_ = sector;
    src.scaling_factor_ = static_cast<Real>(scaling);
    src.species_map_.AddMapping("NOx", "NOx", 1.0);
    return src;
  }

}  // namespace

// ---------------------------------------------------------------------
// E1 / surface_flux sums when sources are in different categories.
// ---------------------------------------------------------------------
TEST(EmissionsTest, DifferentCategoriesSum)
{
  TempDir dir;
  const int n_cells = 4;
  const std::string p1 = MakeFile(dir, "a.nc", n_cells, 1.0e-9);
  const std::string p2 = MakeFile(dir, "b.nc", n_cells, 2.0e-9);

  Emissions module = EmissionsBuilder()
                         .SetGridDimensions(n_cells, /*n_vl=*/2)
                         .AddSource(MakeSource("A", p1, /*cat=*/0, /*hier=*/1))
                         .AddSource(MakeSource("B", p2, /*cat=*/1, /*hier=*/1))
                         .Build();

  const auto state = module.Run(/*time_sec=*/1800.0, /*dt=*/60.0);

  for (int ic = 0; ic < n_cells; ++ic)
  {
    EXPECT_NEAR(static_cast<double>(state.surface_flux_(ic, "NOx")), 3.0e-9, kFluxTol);
  }
}

// ---------------------------------------------------------------------
// Same category, B higher hierarchy, both nonzero -> B shadows A.
// ---------------------------------------------------------------------
TEST(EmissionsTest, SameCategoryHigherHierarchyShadows)
{
  TempDir dir;
  const int n_cells = 4;
  const std::string p_low = MakeFile(dir, "low.nc", n_cells, 5.0e-9);
  const std::string p_high = MakeFile(dir, "high.nc", n_cells, 9.0e-9);

  Emissions module = EmissionsBuilder()
                         .SetGridDimensions(n_cells, /*n_vl=*/2)
                         .AddSource(MakeSource("low", p_low, /*cat=*/0, /*hier=*/1))
                         .AddSource(MakeSource("high", p_high, /*cat=*/0, /*hier=*/2))
                         .Build();

  const auto state = module.Run(1800.0, 60.0);

  for (int ic = 0; ic < n_cells; ++ic)
  {
    EXPECT_NEAR(static_cast<double>(state.surface_flux_(ic, "NOx")), 9.0e-9, kFluxTol);  // high wins; low does NOT add
  }
}

TEST(EmissionsTest, HierarchyWinnerUsesItsNormalizedVerticalProfile)
{
  TempDir dir;
  const int n_cells = 3;
  const int n_levels = 3;
  const std::string p_low = MakeFile(dir, "profile_low.nc", n_cells, 5.0e-9);
  const std::string p_high = MakeFile(dir, "profile_high.nc", n_cells, 8.0e-9);
  Source low = MakeSource("low", p_low, 0, 1);
  Source high = MakeSource("high", p_high, 0, 2);
  high.vertical_injection_ = VerticalInjection::Profile;
  high.vertical_profile_ = { 0.0, 0.25, 0.75 };

  Emissions module = EmissionsBuilder()
                         .SetGridDimensions(n_cells, n_levels)
                         .AddSource(low)
                         .AddSource(high)
                         .Build();
  const auto state = module.Run(1800.0, 60.0);

  EXPECT_TRUE(state.has_layer_flux_);
  for (int cell = 0; cell < n_cells; ++cell)
  {
    EXPECT_NEAR(static_cast<double>(state.surface_flux_(cell, "NOx")), 8.0e-9, kFluxTol);
    Real layer_sum = Real{ 0 };
    const std::vector<double> expected = { 0.0, 2.0e-9, 6.0e-9 };
    for (int level = 0; level < n_levels; ++level)
    {
      const std::size_t index = static_cast<std::size_t>(level) * n_cells + cell;
      EXPECT_NEAR(static_cast<double>(state.layer_flux_[index]), expected[level], kFluxTol);
      layer_sum += state.layer_flux_[index];
    }
    EXPECT_EQ(layer_sum, state.surface_flux_.At(0, cell));
  }
}

TEST(EmissionsTest, DifferentCategoryProfilesCloseToColumnTotal)
{
  TempDir dir;
  const int n_cells = 2;
  const int n_levels = 3;
  Source surface = MakeSource("surface", MakeFile(dir, "surface.nc", n_cells, 2.0e-9), 0, 1);
  Source elevated = MakeSource("elevated", MakeFile(dir, "elevated.nc", n_cells, 6.0e-9), 1, 1);
  elevated.vertical_injection_ = VerticalInjection::Profile;
  elevated.vertical_profile_ = { 0.0, 0.5, 0.5 };
  Emissions module = EmissionsBuilder()
                         .SetGridDimensions(n_cells, n_levels)
                         .AddSource(surface)
                         .AddSource(elevated)
                         .Build();

  const auto state = module.Run(1800.0, 60.0);
  for (int cell = 0; cell < n_cells; ++cell)
  {
    EXPECT_NEAR(static_cast<double>(state.surface_flux_(cell, "NOx")), 8.0e-9, kFluxTol);
    EXPECT_NEAR(static_cast<double>(state.layer_flux_[cell]), 2.0e-9, kFluxTol);
    EXPECT_NEAR(static_cast<double>(state.layer_flux_[n_cells + cell]), 3.0e-9, kFluxTol);
    EXPECT_NEAR(static_cast<double>(state.layer_flux_[2 * n_cells + cell]), 3.0e-9, kFluxTol);
    const Real sum =
        state.layer_flux_[cell] + state.layer_flux_[n_cells + cell] + state.layer_flux_[2 * n_cells + cell];
    EXPECT_EQ(sum, state.surface_flux_.At(0, cell));
  }
}

// Two large sources round differently in the column and layer sums; the
// closure correction (about -1.6e-27 here) must not go into the 1.5e-27 top level.
TEST(EmissionsTest, ClosureCorrectionNeverMakesTinyTopLevelNegative)
{
  TempDir dir;
  const int n_cells = 1;
  const int n_levels = 4;
  Source a = MakeSource("a", MakeFile(dir, "a.nc", n_cells, 5.0e-12), 0, 1);
  a.vertical_injection_ = VerticalInjection::Profile;
  a.vertical_profile_ = { 0.0, 1.0 / 6.0, 5.0 / 6.0, 0.0 };
  Source b = MakeSource("b", MakeFile(dir, "b.nc", n_cells, 6.5e-12), 1, 1);
  b.vertical_injection_ = VerticalInjection::Profile;
  b.vertical_profile_ = { 2.0 / 3.0, 1.0 / 3.0, 0.0, 0.0 };
  Source tiny = MakeSource("tiny", MakeFile(dir, "tiny.nc", n_cells, 1.5e-27), 2, 1);
  tiny.vertical_injection_ = VerticalInjection::Profile;
  tiny.vertical_profile_ = { 0.0, 0.0, 0.0, 1.0 };
  Emissions module =
      EmissionsBuilder().SetGridDimensions(n_cells, n_levels).AddSource(a).AddSource(b).AddSource(tiny).Build();

  const auto state = module.Run(1800.0, 60.0);
  const double column = static_cast<double>(state.surface_flux_.At(0, 0));
  double sum = 0.0;
  for (int level = 0; level < n_levels; ++level)
  {
    EXPECT_GE(state.layer_flux_[level], Real{ 0 }) << "level " << level;
    sum += static_cast<double>(state.layer_flux_[level]);
  }
  EXPECT_NEAR(sum, column, 4.0 * std::numeric_limits<Real>::epsilon() * column);
}

// A profile summing to 1 + 6e-13 (within the builder's tolerance) with a
// tiny top fraction leaves a negative per-source residual in that level.
TEST(EmissionsTest, ProfileResidualNeverMakesTinyTopLevelNegative)
{
  TempDir dir;
  const int n_cells = 1;
  const int n_levels = 3;
  Source src = MakeSource("src", MakeFile(dir, "src.nc", n_cells, 8.0e-9), 0, 1);
  src.vertical_injection_ = VerticalInjection::Profile;
  src.vertical_profile_ = { 0.5, 0.5 + 5.0e-13, 1.0e-13 };
  Emissions module = EmissionsBuilder().SetGridDimensions(n_cells, n_levels).AddSource(src).Build();

  const auto state = module.Run(1800.0, 60.0);
  const double column = static_cast<double>(state.surface_flux_.At(0, 0));
  double sum = 0.0;
  for (int level = 0; level < n_levels; ++level)
  {
    EXPECT_GE(state.layer_flux_[level], Real{ 0 }) << "level " << level;
    sum += static_cast<double>(state.layer_flux_[level]);
  }
  EXPECT_NEAR(sum, column, 4.0 * std::numeric_limits<Real>::epsilon() * column);
}

// ---------------------------------------------------------------------
// Same category, B higher hierarchy, B has bit-exact 0 -> A wins.
// ---------------------------------------------------------------------
TEST(EmissionsTest, FallThroughWhenHigherHierarchyIsBitExactZero)
{
  TempDir dir;
  const int n_cells = 4;
  const std::string p_low = MakeFile(dir, "low.nc", n_cells, 5.0e-9);
  const std::string p_high = MakeFile(dir, "high.nc", n_cells, 0.0);  // bit-exact

  Emissions module = EmissionsBuilder()
                         .SetGridDimensions(n_cells, /*n_vl=*/2)
                         .AddSource(MakeSource("low", p_low, /*cat=*/0, /*hier=*/1))
                         .AddSource(MakeSource("high", p_high, /*cat=*/0, /*hier=*/2))
                         .Build();

  const auto state = module.Run(1800.0, 60.0);

  for (int ic = 0; ic < n_cells; ++ic)
  {
    EXPECT_NEAR(static_cast<double>(state.surface_flux_(ic, "NOx")), 5.0e-9, kFluxTol);
  }
}

// ---------------------------------------------------------------------
// Per-source scaling_factor applied before hierarchy resolution:
// A alone, scaling=0.5, flux=2e-9 -> surface = 1e-9.
// ---------------------------------------------------------------------
TEST(EmissionsTest, PerSourceScalingAppliedBeforeHierarchy)
{
  TempDir dir;
  const int n_cells = 4;
  const std::string path = MakeFile(dir, "a.nc", n_cells, 2.0e-9);

  Emissions module = EmissionsBuilder()
                         .SetGridDimensions(n_cells, 2)
                         .AddSource(MakeSource("A", path, 0, 1, /*sector=*/"", /*scaling=*/0.5))
                         .Build();

  const auto state = module.Run(1800.0, 60.0);

  for (int ic = 0; ic < n_cells; ++ic)
  {
    EXPECT_NEAR(static_cast<double>(state.surface_flux_(ic, "NOx")), 1.0e-9, kFluxTol);
  }
}

TEST(EmissionsTest, SelectedModeIsBitwiseEqualToFullGrid)
{
  TempDir dir;
  const int n_cells = 6;
  const std::string path = dir.File("selected.nc");
  const std::vector<double> data = {
    1.0e-9, 2.0e-9, 3.0e-9, 4.0e-9, 5.0e-9, 6.0e-9,
    2.0e-9, 4.0e-9, 6.0e-9, 8.0e-9, 10.0e-9, 12.0e-9,
  };
  UptempoNcOptions options;
  options.write_grid_metadata = true;
  CreateUptempoTestNetCDF(
      path,
      2,
      n_cells,
      { "1970-01-01_00:00:00", "1970-01-01_01:00:00" },
      { "NOx" },
      { data },
      options);
  Source source = MakeSource("source", path, 0, 1);
  source.convention_ = "uptempo";

  Emissions full = EmissionsBuilder()
                       .SetGridDimensions(n_cells, 2)
                       .AddSource(source)
                       .Build();
  const std::vector<int> selected_ids = { 6, 2, 3 };
  Emissions selected = EmissionsBuilder()
                           .SetGridDimensions(n_cells, 2)
                           .SetCellSelection(selected_ids)
                           .AddSource(source)
                           .Build();

  const auto full_state = full.Run(1800.0, 60.0);
  const auto selected_state = selected.Run(1800.0, 60.0);
  ASSERT_EQ(selected_state.n_cells_, static_cast<int>(selected_ids.size()));
  for (std::size_t i = 0; i < selected_ids.size(); ++i)
  {
    EXPECT_EQ(
        selected_state.surface_flux_(static_cast<int>(i), "NOx"),
        full_state.surface_flux_(selected_ids[i] - 1, "NOx"));
  }

  ASSERT_TRUE(selected.HasInventoryGridMetadata());
  const auto& metadata = selected.GridMetadata();
  EXPECT_EQ(metadata.selected_global_cell_ids_, selected_ids);
  EXPECT_EQ(metadata.index_to_cell_id_, (std::vector<std::int64_t>{ 6, 2, 3 }));
  ASSERT_NE(metadata.FindField("xCell"), nullptr);
  EXPECT_EQ(metadata.FindField("xCell")->values_, (std::vector<double>{ 600.0, 200.0, 300.0 }));
}

TEST(EmissionsTest, SelectedModeRejectsInventoryWithoutExactGridMetadata)
{
  TempDir dir;
  const int n_cells = 3;
  const std::string path = dir.File("legacy_uptempo.nc");
  std::vector<double> data(2 * n_cells, 1.0e-9);
  CreateUptempoTestNetCDF(
      path,
      2,
      n_cells,
      { "1970-01-01_00:00:00", "1970-01-01_01:00:00" },
      { "NOx" },
      { data });
  Source source = MakeSource("legacy", path, 0, 1);
  source.convention_ = "uptempo";
  Emissions selected = EmissionsBuilder()
                           .SetGridDimensions(n_cells, 2)
                           .SetCellSelection({ 3, 1 })
                           .AddSource(source)
                           .Build();

  try
  {
    (void)selected.Run(1800.0, 60.0);
    FAIL() << "expected missing exact-grid metadata to fail";
  }
  catch (const MiemException& error)
  {
    EXPECT_EQ(error.Code(), MIEM_VALIDATION_ERROR_CODE_INVALID_GRID_METADATA);
  }
}

TEST(EmissionsTest, ConflictingSourceGridMetadataIsRejected)
{
  TempDir dir;
  const int n_cells = 3;
  std::vector<double> data(2 * n_cells, 1.0e-9);
  UptempoNcOptions first_options;
  first_options.write_grid_metadata = true;
  UptempoNcOptions second_options = first_options;
  second_options.grid_coordinate_offset = 0.5;
  const std::string first_path = dir.File("first.nc");
  const std::string second_path = dir.File("second.nc");
  const std::vector<std::string> stamps = { "1970-01-01_00:00:00", "1970-01-01_01:00:00" };
  CreateUptempoTestNetCDF(first_path, 2, n_cells, stamps, { "NOx" }, { data }, first_options);
  CreateUptempoTestNetCDF(second_path, 2, n_cells, stamps, { "NOx" }, { data }, second_options);
  Source first = MakeSource("first", first_path, 0, 1);
  first.convention_ = "uptempo";
  Source second = MakeSource("second", second_path, 1, 1);
  second.convention_ = "uptempo";
  Emissions module = EmissionsBuilder()
                         .SetGridDimensions(n_cells, 2)
                         .AddSource(first)
                         .AddSource(second)
                         .Build();

  try
  {
    (void)module.Run(1800.0, 60.0);
    FAIL() << "expected inconsistent source metadata to fail";
  }
  catch (const MiemException& error)
  {
    EXPECT_EQ(error.Code(), MIEM_VALIDATION_ERROR_CODE_INCONSISTENT_GRID_METADATA);
  }
}

// ---------------------------------------------------------------------
// Diagnostics are opt-in and follow hierarchy selection, so a shadowed
// source cannot appear in a group while being absent from the total.
// ---------------------------------------------------------------------
TEST(EmissionsTest, SelectedSectorFluxUsesHierarchyWinner)
{
  TempDir dir;
  const int n_cells = 3;
  const std::string p_low = MakeFile(dir, "low.nc", n_cells, 1.0e-9);
  const std::string p_high = MakeFile(dir, "high.nc", n_cells, 7.0e-9);

  DiagnosticSelection diagnostics;
  diagnostics.sectors_ = { "anthropogenic" };
  diagnostics.max_fields_ = 1;
  Emissions module = EmissionsBuilder()
                         .SetGridDimensions(n_cells, 2)
                         .SetDiagnosticSelection(diagnostics)
                         .AddSource(MakeSource("low", p_low, 0, 1, /*sector=*/"anthropogenic"))
                         .AddSource(MakeSource("high", p_high, 0, 2, /*sector=*/"anthropogenic"))
                         .Build();

  const auto state = module.Run(1800.0, 60.0);

  // surface_flux_ reflects hierarchy winner (7e-9).
  for (int ic = 0; ic < n_cells; ++ic)
  {
    EXPECT_NEAR(static_cast<double>(state.surface_flux_(ic, "NOx")), 7.0e-9, kFluxTol);
  }

  // The requested sector receives only the hierarchy winner.
  const EmissionsArray* anthro = state.GetSectorFlux("anthropogenic");
  ASSERT_NE(anthro, nullptr);
  for (int ic = 0; ic < n_cells; ++ic)
  {
    EXPECT_NEAR(static_cast<double>((*anthro)(ic, "NOx")), 7.0e-9, kFluxTol);
  }
}

TEST(EmissionsTest, EmptyDiagnosticSelectionAllocatesNoGroups)
{
  TempDir dir;
  const int n_cells = 2;
  Emissions module = EmissionsBuilder()
                         .SetGridDimensions(n_cells, 2)
                         .AddSource(MakeSource("source", MakeFile(dir, "none.nc", n_cells, 1.0e-9), 0, 1, "anthro"))
                         .Build();
  const auto state = module.Run(1800.0, 60.0);
  EXPECT_TRUE(state.sector_fluxes_.empty());
  EXPECT_TRUE(state.category_fluxes_.empty());
  EXPECT_TRUE(state.sector_layer_fluxes_.empty());
  EXPECT_TRUE(state.category_layer_fluxes_.empty());
}

TEST(EmissionsTest, SelectedCategoryAndSectorLayerDiagnosticsCloseToColumns)
{
  TempDir dir;
  const int n_cells = 2;
  const int n_levels = 3;
  Source surface = MakeSource("surface", MakeFile(dir, "diag_surface.nc", n_cells, 2.0e-9), 0, 1, "ground");
  Source elevated = MakeSource("elevated", MakeFile(dir, "diag_elevated.nc", n_cells, 6.0e-9), 1, 1, "stack");
  elevated.vertical_injection_ = VerticalInjection::Profile;
  elevated.vertical_profile_ = { 0.0, 0.25, 0.75 };
  DiagnosticSelection diagnostics;
  diagnostics.sectors_ = { "ground", "stack" };
  diagnostics.categories_ = { 0, 1 };
  diagnostics.layered_output_ = true;
  diagnostics.max_fields_ = 12;  // 1 species * 4 groups * 3 levels
  Emissions module = EmissionsBuilder()
                         .SetGridDimensions(n_cells, n_levels)
                         .SetDiagnosticSelection(diagnostics)
                         .AddSource(surface)
                         .AddSource(elevated)
                         .Build();

  const auto state = module.Run(1800.0, 60.0);
  ASSERT_EQ(state.sector_names_, (std::vector<std::string>{ "ground", "stack" }));
  ASSERT_EQ(state.category_ids_, (std::vector<int>{ 0, 1 }));
  for (int cell = 0; cell < n_cells; ++cell)
  {
    const auto* category_zero = state.GetCategoryFlux(0);
    const auto* category_one = state.GetCategoryFlux(1);
    const auto* ground = state.GetSectorFlux("ground");
    const auto* stack = state.GetSectorFlux("stack");
    ASSERT_NE(category_zero, nullptr);
    ASSERT_NE(category_one, nullptr);
    ASSERT_NE(ground, nullptr);
    ASSERT_NE(stack, nullptr);
    EXPECT_NEAR(static_cast<double>((*category_zero)(cell, "NOx")), 2.0e-9, kFluxTol);
    EXPECT_NEAR(static_cast<double>((*category_one)(cell, "NOx")), 6.0e-9, kFluxTol);
    EXPECT_EQ((*category_zero)(cell, "NOx"), (*ground)(cell, "NOx"));
    EXPECT_EQ((*category_one)(cell, "NOx"), (*stack)(cell, "NOx"));
    EXPECT_EQ(
        (*category_zero)(cell, "NOx") + (*category_one)(cell, "NOx"),
        state.surface_flux_(cell, "NOx"));

    const auto expect_layer_closure = [&](const EmissionsArray* column, const std::vector<Real>* layered)
    {
      ASSERT_NE(layered, nullptr);
      Real sum = Real{ 0 };
      for (int level = 0; level < n_levels; ++level)
      {
        sum += (*layered)[static_cast<std::size_t>(level) * n_cells + cell];
      }
      EXPECT_EQ(sum, (*column)(cell, "NOx"));
    };
    expect_layer_closure(category_zero, state.GetCategoryLayerFlux(0));
    expect_layer_closure(category_one, state.GetCategoryLayerFlux(1));
    expect_layer_closure(ground, state.GetSectorLayerFlux("ground"));
    expect_layer_closure(stack, state.GetSectorLayerFlux("stack"));
    const auto* category_one_layers = state.GetCategoryLayerFlux(1);
    EXPECT_EQ((*category_one_layers)[cell], Real{ 0 });
    EXPECT_NEAR(static_cast<double>((*category_one_layers)[n_cells + cell]), 1.5e-9, kFluxTol);
    EXPECT_NEAR(static_cast<double>((*category_one_layers)[2 * n_cells + cell]), 4.5e-9, kFluxTol);
  }
}

// ---------------------------------------------------------------------
// Source-ordering commutativity: swapping the source list order yields
// the same surface flux.
// ---------------------------------------------------------------------
TEST(EmissionsTest, OrderingDoesNotAffectOutput)
{
  TempDir dir;
  const int n_cells = 3;
  const std::string p1 = MakeFile(dir, "a.nc", n_cells, 1.0e-9);
  const std::string p2 = MakeFile(dir, "b.nc", n_cells, 2.0e-9);

  Emissions m1 = EmissionsBuilder()
                     .SetGridDimensions(n_cells, 2)
                     .AddSource(MakeSource("A", p1, 0, 1))
                     .AddSource(MakeSource("B", p2, 1, 1))
                     .Build();

  Emissions m2 = EmissionsBuilder()
                     .SetGridDimensions(n_cells, 2)
                     .AddSource(MakeSource("B", p2, 1, 1))
                     .AddSource(MakeSource("A", p1, 0, 1))
                     .Build();

  const auto s1 = m1.Run(1800.0, 60.0);
  const auto s2 = m2.Run(1800.0, 60.0);

  for (int ic = 0; ic < n_cells; ++ic)
  {
    EXPECT_NEAR(
        static_cast<double>(s1.surface_flux_(ic, "NOx")), static_cast<double>(s2.surface_flux_(ic, "NOx")), kFluxTol);
  }
}
