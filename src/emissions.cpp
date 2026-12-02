// Copyright (C) 2026 University Corporation for Atmospheric Research
// SPDX-License-Identifier: Apache-2.0

#include <miem/emissions.hpp>
#include <miem/flux_converter.hpp>
#include <miem/source_factory.hpp>
#include <miem/util/error.hpp>
#include <miem/util/miem_exception.hpp>

#include <algorithm>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>

namespace miem
{

  namespace
  {
    // Fluxes are non-negative, so a roundoff correction that would push its
    // target level below zero goes to the largest level instead.
    template<typename LevelAt>
    void AddNonNegativeCorrection(int n_levels, int target, Real correction, LevelAt&& level)
    {
      if (level(target) + correction < Real{ 0 })
      {
        for (int l = 0; l < n_levels; ++l)
        {
          if (level(l) > level(target))
          {
            target = l;
          }
        }
      }
      level(target) += correction;
    }
  }  // namespace

  void Emissions::BuildSources(const std::vector<Source>& sources)
  {
    std::set<std::string> species_set;
    for (const auto& src : sources)
    {
      std::unique_ptr<EmissionSource> source;
      try
      {
        source = SourceFactory::Create(src);
      }
      catch (const MiemException& e)
      {
        // Tag the underlying factory error with the source name so the
        // caller sees "source '<name>' failed to construct: <reason>"
        // while preserving the original category/code.
        throw MiemException(e.Category(), e.Code(), "source '" + src.name_ + "' failed to construct: " + e.what());
      }
      const auto sp = source->QuerySpecies();
      species_set.insert(sp.begin(), sp.end());
      std::vector<Real> vertical_profile(static_cast<std::size_t>(n_vert_levels_), Real{ 0 });
      if (src.vertical_injection_ == VerticalInjection::Profile)
      {
        std::transform(
            src.vertical_profile_.begin(),
            src.vertical_profile_.end(),
            vertical_profile.begin(),
            [](double fraction) { return static_cast<Real>(fraction); });
      }
      else
      {
        vertical_profile.front() = Real{ 1 };
      }
      sources_.push_back(SourceEntry{
          std::move(source),
          src.category_,
          src.hierarchy_,
          src.sector_,
          src.scaling_factor_,
          std::move(vertical_profile),
      });
    }

    aggregated_species_.assign(species_set.begin(), species_set.end());
  }

  // Constructed only by EmissionsBuilder::Build(), which has already
  // validated the configuration.  A source-factory rejection here would mean
  // Validate() missed it, so we let it propagate (tagged with the source
  // name) rather than swallow it from a constructor.
  Emissions::Emissions(
      const std::vector<Source>& sources,
      int global_n_cells,
      int n_vert_levels,
      CellSelection cell_selection,
      DiagnosticSelection diagnostic_selection)
      : global_n_cells_(global_n_cells),
        n_cells_(cell_selection.SelectedCellCount(global_n_cells)),
        n_vert_levels_(n_vert_levels),
        cell_selection_(std::move(cell_selection)),
        diagnostic_selection_(std::move(diagnostic_selection))
  {
    BuildSources(sources);  // throws MiemException on factory failure
  }

  void Emissions::ResolveHostIndices(const std::vector<std::string>& host_species, std::vector<int>& indices) const
  {
    indices.assign(aggregated_species_.size(), -1);

    std::map<std::string, int> host_map;
    for (int i = 0; i < static_cast<int>(host_species.size()); ++i)
    {
      host_map[host_species[i]] = i;
    }

    for (int i = 0; i < static_cast<int>(aggregated_species_.size()); ++i)
    {
      auto it = host_map.find(aggregated_species_[i]);
      if (it != host_map.end())
      {
        indices[i] = it->second;
      }
    }
  }

  EmissionsState Emissions::Run(double sim_time_sec, double /*dt_sec*/)
  {
    const int n_agg = static_cast<int>(aggregated_species_.size());

    EmissionsState state(n_agg, n_cells_, n_vert_levels_);
    state.species_names_ = aggregated_species_;
    state.surface_flux_.SetSpecies(aggregated_species_);
    state.has_layer_flux_ = true;

    std::map<std::string, int> agg_idx;
    for (int i = 0; i < n_agg; ++i)
    {
      agg_idx[aggregated_species_[i]] = i;
    }

    const std::size_t flux_size = static_cast<std::size_t>(n_agg) * n_cells_;
    const std::size_t layered_flux_size = flux_size * static_cast<std::size_t>(n_vert_levels_);

    for (const auto& sector : diagnostic_selection_.sectors_)
    {
      EmissionsArray flux(n_agg, n_cells_);
      flux.SetSpecies(aggregated_species_);
      state.sector_fluxes_.emplace(sector, std::move(flux));
      state.sector_names_.push_back(sector);
      if (diagnostic_selection_.layered_output_)
      {
        state.sector_layer_fluxes_.emplace(sector, std::vector<Real>(layered_flux_size, Real{ 0 }));
      }
    }
    for (const int category : diagnostic_selection_.categories_)
    {
      EmissionsArray flux(n_agg, n_cells_);
      flux.SetSpecies(aggregated_species_);
      state.category_fluxes_.emplace(category, std::move(flux));
      state.category_ids_.push_back(category);
      if (diagnostic_selection_.layered_output_)
      {
        state.category_layer_fluxes_.emplace(category, std::vector<Real>(layered_flux_size, Real{ 0 }));
      }
    }

    // Per-source flux + metadata for HEMCO-style aggregation.
    struct SourceFlux
    {
      int category_;
      int hierarchy_;
      std::string sector_;
      std::vector<Real> flux_;  // (n_agg * n_cells)
      const std::vector<Real>* vertical_profile_;
    };

    std::vector<SourceFlux> source_fluxes;
    source_fluxes.reserve(sources_.size());

    // EmissionSource::Update throws MiemException on failure; it propagates
    // directly to the caller (and onward to musica::HandleErrors at the C
    // boundary), preserving the original IO/Validation category and code.
    for (auto& entry : sources_)
    {
      std::vector<Real> src_flux;
      std::vector<std::string> src_species;
      entry.source_->UpdateSelected(
          sim_time_sec,
          global_n_cells_,
          cell_selection_.global_cell_ids_,
          src_flux,
          src_species);

      const auto& source_metadata = entry.source_->GridMetadata();
      if (!grid_metadata_initialized_)
      {
        inventory_grid_metadata_ = source_metadata;
        grid_metadata_initialized_ = true;
      }
      else if (inventory_grid_metadata_ != source_metadata)
      {
        throw MiemException(
            MIEM_ERROR_CATEGORY_VALIDATION,
            MIEM_VALIDATION_ERROR_CODE_INCONSISTENT_GRID_METADATA,
            "Emissions: source '" + entry.source_->Name() +
                "' reports inventory grid metadata that differs from the first configured source or an earlier file.");
      }

      std::vector<Real> mapped(flux_size, Real{ 0 });
      const int n_src_sp = static_cast<int>(src_species.size());
      for (int isp = 0; isp < n_src_sp; ++isp)
      {
        const auto it = agg_idx.find(src_species[isp]);
        if (it == agg_idx.end())
        {
          continue;
        }
        const int dst_idx = it->second;
        for (int ic = 0; ic < n_cells_; ++ic)
        {
          mapped[static_cast<std::size_t>(dst_idx) * n_cells_ + ic] =
              src_flux[static_cast<std::size_t>(isp) * n_cells_ + ic] * entry.scaling_factor_;
        }
      }

      source_fluxes.push_back(SourceFlux{
          entry.category_,
          entry.hierarchy_,
          entry.sector_,
          std::move(mapped),
          &entry.vertical_profile_,
      });
    }

    // HEMCO-style aggregation: within each category the highest-hierarchy
    // source wins per (species, cell); categories are summed.
    std::set<int> categories;
    for (const auto& sf : source_fluxes)
    {
      categories.insert(sf.category_);
    }

    std::vector<Real> source_levels(static_cast<std::size_t>(n_vert_levels_), Real{ 0 });
    for (int cat : categories)
    {
      std::vector<const SourceFlux*> cat_sources;
      for (const auto& sf : source_fluxes)
      {
        if (sf.category_ == cat)
        {
          cat_sources.push_back(&sf);
        }
      }
      std::sort(
          cat_sources.begin(),
          cat_sources.end(),
          [](const SourceFlux* a, const SourceFlux* b) { return a->hierarchy_ > b->hierarchy_; });

      for (int isp = 0; isp < n_agg; ++isp)
      {
        for (int ic = 0; ic < n_cells_; ++ic)
        {
          const std::size_t idx = static_cast<std::size_t>(isp) * n_cells_ + ic;
          for (const auto* src : cat_sources)
          {
            if (src->flux_[idx] != Real{ 0 })
            {
              const Real chosen_flux = src->flux_[idx];
              state.surface_flux_.At(isp, ic) += chosen_flux;
              auto category_flux = state.category_fluxes_.find(cat);
              if (category_flux != state.category_fluxes_.end())
              {
                category_flux->second.At(isp, ic) += chosen_flux;
              }
              auto sector_flux = state.sector_fluxes_.find(src->sector_);
              if (sector_flux != state.sector_fluxes_.end())
              {
                sector_flux->second.At(isp, ic) += chosen_flux;
              }

              auto category_layer_flux = state.category_layer_fluxes_.find(cat);
              auto sector_layer_flux = state.sector_layer_fluxes_.find(src->sector_);

              int residual_level = 0;
              for (int level = 0; level < n_vert_levels_; ++level)
              {
                if ((*src->vertical_profile_)[static_cast<std::size_t>(level)] > Real{ 0 })
                {
                  residual_level = level;
                }
              }
              Real assigned_flux = Real{ 0 };
              for (int level = 0; level < n_vert_levels_; ++level)
              {
                source_levels[static_cast<std::size_t>(level)] = Real{ 0 };
                if (level != residual_level)
                {
                  source_levels[static_cast<std::size_t>(level)] =
                      chosen_flux * (*src->vertical_profile_)[static_cast<std::size_t>(level)];
                  assigned_flux += source_levels[static_cast<std::size_t>(level)];
                }
              }
              AddNonNegativeCorrection(
                  n_vert_levels_,
                  residual_level,
                  chosen_flux - assigned_flux,
                  [&](int level) -> Real& { return source_levels[static_cast<std::size_t>(level)]; });
              for (int level = 0; level < n_vert_levels_; ++level)
              {
                const Real level_flux = source_levels[static_cast<std::size_t>(level)];
                const std::size_t layer_index =
                    (static_cast<std::size_t>(isp) * n_vert_levels_ + level) * n_cells_ + ic;
                state.layer_flux_[layer_index] += level_flux;
                if (category_layer_flux != state.category_layer_fluxes_.end())
                {
                  category_layer_flux->second[layer_index] += level_flux;
                }
                if (sector_layer_flux != state.sector_layer_fluxes_.end())
                {
                  sector_layer_flux->second[layer_index] += level_flux;
                }
              }
              break;
            }
          }
        }
      }
    }

    // Close a layered buffer against its column field. Each chosen source is
    // already residual-corrected, but group/category addition and layer
    // summation can round in a different order. Put only that roundoff in the
    // highest populated level.
    const auto close_layered_flux = [&](const EmissionsArray& column_flux, std::vector<Real>& layer_flux)
    {
      for (int isp = 0; isp < n_agg; ++isp)
      {
        for (int ic = 0; ic < n_cells_; ++ic)
        {
          Real layer_sum = Real{ 0 };
          int highest_populated_level = 0;
          for (int level = 0; level < n_vert_levels_; ++level)
          {
            const std::size_t layer_index =
                (static_cast<std::size_t>(isp) * n_vert_levels_ + level) * n_cells_ + ic;
            layer_sum += layer_flux[layer_index];
            if (layer_flux[layer_index] != Real{ 0 })
            {
              highest_populated_level = level;
            }
          }
          AddNonNegativeCorrection(
              n_vert_levels_,
              highest_populated_level,
              column_flux.At(isp, ic) - layer_sum,
              [&](int level) -> Real&
              { return layer_flux[(static_cast<std::size_t>(isp) * n_vert_levels_ + level) * n_cells_ + ic]; });
        }
      }
    };
    close_layered_flux(state.surface_flux_, state.layer_flux_);

    for (auto& [sector, layer_flux] : state.sector_layer_fluxes_)
    {
      close_layered_flux(state.sector_fluxes_.at(sector), layer_flux);
    }
    for (auto& [category, layer_flux] : state.category_layer_fluxes_)
    {
      close_layered_flux(state.category_fluxes_.at(category), layer_flux);
    }

    return state;
  }

  EmissionsState Emissions::Run(
      double sim_time_sec,
      double dt_sec,
      const Real* air_density,
      const Real* layer_thickness,
      int n_atm_elements)
  {
    EmissionsState state = Run(sim_time_sec, dt_sec);  // throws on failure
    FluxConverter::Apply(state, air_density, layer_thickness, n_atm_elements);
    return state;
  }

}  // namespace miem
