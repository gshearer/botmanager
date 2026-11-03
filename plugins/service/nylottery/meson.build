nylottery_include = include_directories('.')

# One .so: the service half plus its own command surface. Legal because
# nylottery is a dependency-graph leaf — see PLUGIN.md §Layer Rules, Rule 1.
nylottery_plugin = shared_library('nylottery',
  ['nylottery.c', 'nylottery_cmd.c'],
  include_directories : [inc_include, nylottery_include],
  dependencies : [json_c_dep],
  override_options : ['b_lundef=false'],
  install : true,
)
