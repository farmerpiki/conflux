import conflux.curated;

int main() {
	auto stage = conflux::json::JsonFileStage::read;
	return stage == conflux::json::JsonFileStage::read ? 0 : 1;
}
