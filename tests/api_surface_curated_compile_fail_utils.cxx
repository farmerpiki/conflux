import conflux.curated;

int main() {
	conflux::utils::LineRange lines{"value"};
	return lines.begin() == lines.end() ? 0 : 1;
}
